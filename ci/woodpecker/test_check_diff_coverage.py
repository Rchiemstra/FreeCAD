#!/usr/bin/env python3
"""Black-box tests for the diff-line coverage gate."""

from __future__ import annotations

import contextlib
import importlib.util
import io
import json
import os
from pathlib import Path
import shlex
import shutil
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

_SCRIPT = Path(__file__).with_name("check-diff-coverage.py")
_spec = importlib.util.spec_from_file_location("check_diff_coverage", _SCRIPT)
assert _spec is not None and _spec.loader is not None
gate = importlib.util.module_from_spec(_spec)
sys.modules["check_diff_coverage"] = gate
_spec.loader.exec_module(gate)


DIFF = """diff --git a/src/App/Widget.cpp b/src/App/Widget.cpp
index 111..222 100644
--- a/src/App/Widget.cpp
+++ b/src/App/Widget.cpp
@@ -10,0 +11,3 @@
+int branch(int value) {
+  if (value > 0)
+    return value;
+}
diff --git a/notes.md b/notes.md
index 111..222 100644
--- a/notes.md
+++ b/notes.md
@@ -1,0 +2 @@
+ignore me
diff --git a/src/3rdParty/vendor.cpp b/src/3rdParty/vendor.cpp
index 111..222 100644
--- a/src/3rdParty/vendor.cpp
+++ b/src/3rdParty/vendor.cpp
@@ -1,0 +1 @@
+int vendor() { return 1; }
"""


class DiffAndThresholdTests(unittest.TestCase):
    def test_parse_keeps_added_code_lines_only(self):
        changed = gate.parse_added_lines(DIFF)
        self.assertEqual(changed["src/App/Widget.cpp"], {11, 12, 13, 14})
        self.assertIn("notes.md", changed)
        self.assertNotIn("deleted.cpp", changed)

    def test_binary_and_devnull_diffs_are_ignored(self):
        text = (
            "diff --git a/blob.bin b/blob.bin\n"
            "Binary files a/blob.bin and b/blob.bin differ\n"
            "diff --git a/old.cpp b/old.cpp\n"
            "--- a/old.cpp\n"
            "+++ /dev/null\n"
            "@@ -1 +0,0 @@\n"
            "-int gone() { return 0; }\n"
        )
        self.assertEqual(gate.parse_added_lines(text), {})

    def test_measured_sources_skip_docs_and_third_party(self):
        selected = gate.measured_sources(gate.parse_added_lines(DIFF))
        self.assertEqual(set(selected), {"src/App/Widget.cpp"})

    def test_native_gate_fixtures_under_ci_are_skipped_but_ci_python_is_not(self):
        changed = {
            "ci/woodpecker/valgrind/controls/memcheck_control.cpp": {1},
            "ci/woodpecker/valgrind/controls/fixture.h": {1},
            "ci/woodpecker/build_cache.py": {1},
            "src/App/Widget.cpp": {1},
        }
        self.assertEqual(
            set(gate.measured_sources(changed)),
            {"ci/woodpecker/build_cache.py", "src/App/Widget.cpp"},
        )

    def test_only_the_four_generated_parser_files_are_skipped(self):
        generated = {
            "src/App/Expression.lex.c",
            "src/App/Expression.tab.c",
            "src/Base/Quantity.lex.c",
            "src/Base/Quantity.tab.c",
        }
        measured = {
            # The files around them, and what the two parsers are made from
            # or included by.
            "src/App/Expression.cpp",
            "src/App/Expression.tab.h",
            "src/App/ExpressionParser.h",
            "src/Base/Quantity.cpp",
            "src/Base/Quantity.h",
            # The same names in another folder, or other files of the same kind.
            "src/App/Quantity.lex.c",
            "src/App/Quantity.tab.c",
            "src/Base/Expression.lex.c",
            "src/Base/Expression.tab.c",
            "src/App/Other.lex.c",
            "src/App/Other.tab.c",
            "src/Mod/Widget/App/Expression.tab.c",
            "src/App/Expression.lex.cpp",
        }
        changed = {name: {1, 2} for name in generated | measured}
        self.assertEqual(
            gate.measured_sources(changed), {name: {1, 2} for name in measured},
        )
        self.assertEqual(gate.measured_sources({name: {1} for name in generated}), {})

    def test_multiconfig_fixture_source_remains_scored(self):
        name = "tests/multiconfig/fixture/main.c"
        changed = {
            name: {1},
            "tests/src/App/ApplicationDirectories.cpp": {1},
            "src/App/ApplicationDirectories.cpp": {1},
        }
        self.assertEqual(gate.measured_sources(changed), changed)
        self.assertFalse(gate.is_test_file(name))
        coverage = {key: {1: gate.LineCov(1, [])} for key in changed}
        result = gate.evaluate_gate(changed, coverage, {}, 85)
        self.assertEqual(
            result.tests, (("tests/src/App/ApplicationDirectories.cpp", 1),),
        )
        self.assertEqual(dict(result.groups)["tooling"].line_total, 1)
        self.assertEqual(dict(result.groups)["freecad"].line_total, 1)
        missing = gate.evaluate_gate({name: {1}}, {}, {}, 85)
        self.assertFalse(missing.ok)
        self.assertIn("unmeasured", gate.format_gate(missing, 85))

    def test_threshold_accepts_exact_85_percent(self):
        self.assertTrue(gate.meets(17, 20, 85))
        self.assertFalse(gate.meets(16, 20, 85))
        self.assertTrue(gate.meets(0, 0, 85))
        with self.assertRaises(ValueError):
            gate.meets(-1, 1, 85)

    def test_removed_lines_do_not_advance_the_new_cursor(self):
        text = (
            "diff --git a/src/App/Widget.cpp b/src/App/Widget.cpp\n"
            "--- a/src/App/Widget.cpp\n"
            "+++ b/src/App/Widget.cpp\n"
            "@@ -4,2 +4,2 @@\n"
            " context\n"
            "-old\n"
            "+new\n"
        )
        self.assertEqual(gate.parse_added_lines(text)["src/App/Widget.cpp"], {5})


class LoaderTests(unittest.TestCase):
    def test_test_file_is_not_taken_for_the_source_file_it_mirrors(self):
        known = {"src/App/Widget.cpp"}
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder).resolve()
            payload = {
                "files": [
                    {"file": f"{root}/src/App/Widget.cpp", "lines": [{"line_number": 7, "count": 1}]},
                    {"file": f"{root}/tests/src/App/Widget.cpp", "lines": [{"line_number": 9, "count": 1}]},
                ]
            }
            for repo_root in (root, None):
                with self.subTest(repo_root=repo_root):
                    loaded = gate.load_gcov_json(payload, repo_root, known)
                    self.assertEqual(list(loaded["src/App/Widget.cpp"]), [7])
            self.assertIsNone(gate._match_source(f"{root}/tests/src/App/Widget.cpp", root, known))
            self.assertEqual(
                gate._match_source(f"{root}/src/App/Widget.cpp", root, known), "src/App/Widget.cpp"
            )

    def test_gcov_merges_duplicate_lines_and_branch_counts(self):
        payload = {
            "files": [{
                "file": "/repo/src/App/Widget.cpp",
                "lines": [
                    {"line_number": 0, "count": 4, "branches": []},
                    {"line_number": 12, "count": 1, "branches": [{"count": 1}, {"count": 0}]},
                    {"line_number": 12, "count": 3, "branches": [{"count": 0}, {"count": 2}]},
                ],
            }]
        }
        loaded = gate.load_gcov_json(payload, known={"src/App/Widget.cpp"})
        line = loaded["src/App/Widget.cpp"][12]
        self.assertEqual(line.count, 3)
        self.assertEqual(line.branches, [1, 2])

    def test_gcov_appends_mismatched_branch_vectors(self):
        payload = {
            "files": [{
                "file": "src/App/Widget.cpp",
                "lines": [
                    {"line_number": 12, "count": 1, "branches": [{"count": 1}]},
                    {"line_number": 12, "count": 1, "branches": [{"count": 1}, {"count": 0}]},
                ],
            }]
        }
        line = gate.load_gcov_json(payload)["src/App/Widget.cpp"][12]
        self.assertEqual(line.branches, [1, 1, 0])

    def test_llvm_segments_and_branch_pairs(self):
        payload = {
            "data": [{
                "files": [{
                    "filename": "src/App/Widget.cpp",
                    "segments": [
                        [12, 1, 2, True, True, False],
                        [12, 8, 0, True, True, False],
                        [13, 1, 0, False, True, False],
                    ],
                    "branches": [
                        [12, 4, 12, 8, 2, 0],
                        {"line": 13, "count": 1},
                        ["bad"],
                    ],
                }]
            }]
        }
        loaded = gate.load_llvm_cov_json(payload, known={"src/App/Widget.cpp"})
        self.assertEqual(loaded["src/App/Widget.cpp"][12].count, 2)
        self.assertEqual(loaded["src/App/Widget.cpp"][12].branches, [2, 0])
        self.assertEqual(loaded["src/App/Widget.cpp"][13].branches, [1])

    def test_llvm_accepts_a_flat_file_list(self):
        payload = {"files": [{"filename": "src/App/Widget.cpp", "segments": [[11, 1, 1, True]]}]}
        loaded = gate.load_llvm_cov_json(payload)
        self.assertEqual(loaded["src/App/Widget.cpp"][11].count, 1)

    def test_coverage_py_records_taken_and_missing_branches(self):
        payload = {
            "files": {
                "src/pkg/widget.py": {
                    "executed_lines": [2],
                    "missing_lines": [4],
                    "executed_branches": [[2, 3]],
                    "missing_branches": [[2, 4]],
                }
            }
        }
        loaded = gate.load_coverage_py_json(payload)
        line = loaded["src/pkg/widget.py"][2]
        self.assertEqual(line.count, 1)
        self.assertEqual(line.branches, [1, 0])
        self.assertEqual(loaded["src/pkg/widget.py"][4].count, 0)


class EvaluateTests(unittest.TestCase):
    def test_negative_control_missing_or_insufficient_coverage_fails(self):
        missing = gate.evaluate(
            {"src/App/New.cpp": {1}},
            {},
            {"src/App/New.cpp": ["int live() { return 1; }"]},
            85,
        )
        self.assertFalse(missing.ok)
        self.assertTrue(any("unmeasured" in item for item in missing.missing))
        short = gate.evaluate(
            {"src/App/New.cpp": {1, 2}},
            {"src/App/New.cpp": {
                1: gate.LineCov(1, [1, 0]),
                2: gate.LineCov(0, []),
            }},
            {},
            85,
        )
        self.assertFalse(short.ok)
        with self.assertRaises(RuntimeError):
            gate.require_cpp_execution([], 0)
        with self.assertRaises(RuntimeError):
            gate.require_cpp_execution([], 4)
        gate.require_cpp_execution(["widget.gcda"], 4)
        changed = {"src/App/Widget.cpp": {1, 2, 3}}
        sources = {"src/App/Widget.cpp": ["// comment", "", "int live() { return 1; }"]}
        report = gate.evaluate(changed, {}, sources, 85)
        self.assertFalse(report.ok)
        self.assertEqual(report.line_total, 1)
        self.assertIn("src/App/Widget.cpp:3 unmeasured line", report.missing)

    def test_non_executable_lines_are_not_missing_instrumentation(self):
        changed = {"src/App/Widget.cpp": {11, 12}}
        coverage = {
            "src/App/Widget.cpp": {
                12: gate.LineCov(count=1, branches=[1, 1]),
            }
        }
        sources = {"src/App/Widget.cpp": [""] * 10 + ["// not executable", "return value;"]}
        report = gate.evaluate(changed, coverage, sources, 85)
        self.assertTrue(report.ok)
        self.assertEqual(report.unmeasured, 0)
        self.assertEqual((report.line_covered, report.line_total), (1, 1))
        self.assertEqual((report.branch_covered, report.branch_total), (2, 2))

    def test_incomplete_report_cannot_pass_on_a_covered_subset(self):
        changed = {"src/App/Widget.cpp": {11, 12}}
        coverage = {
            "src/App/Widget.cpp": {
                12: gate.LineCov(count=1, branches=[1, 1]),
            }
        }
        sources = {"src/App/Widget.cpp": [""] * 10 + ["return other();", "return value;"]}
        report = gate.evaluate(changed, coverage, sources, 85)
        self.assertFalse(report.ok)
        self.assertEqual(report.unmeasured, 1)
        self.assertIn("src/App/Widget.cpp:11 unmeasured line", report.missing)
        # No source text at all is also incomplete, not a non-executable line.
        blind = gate.evaluate(changed, coverage, {}, 85)
        self.assertFalse(blind.ok)
        self.assertGreaterEqual(blind.unmeasured, 1)
        with self.assertRaises(RuntimeError):
            gate.require_cpp_execution(["widget.gcda"], 0)

    def test_python_statement_lines_follow_coverage_py(self):
        source = [
            '"""Module docstring."""',          # 1 not executable
            "def call(",                        # 2
            "    value,",                       # 3 -> 2
            ") -> int:",                        # 4 -> 2
            '    """Doc',                       # 5 not executable
            '    string."""',                   # 6 not executable
            "    try:",                         # 7
            "        table = {",                # 8
            '            "k": value,',          # 9 -> 8
            "        }",                        # 10 -> 8
            "    finally:",                     # 11 not executable
            "        pass",                     # 12
            "    if value:",                    # 13
            "        return table[",            # 14
            '            "k"',                  # 15 -> 14
            "        ]",                        # 16 -> 14
            "    else:",                        # 17 not executable
            "        return 0",                 # 18
        ]
        lines = gate._python_statement_lines(source)
        for number in (1, 5, 6, 11, 17):
            self.assertNotIn(number, lines)
        for number, first in ((3, 2), (4, 2), (9, 8), (10, 8), (15, 14), (16, 14), (18, 18)):
            self.assertEqual(lines[number], first)
        self.assertIsNone(gate._python_statement_lines(["def broken(:"]))

    def test_python_continuation_lines_inherit_their_statement(self):
        source = [
            "def call(",          # 1
            "    value,",         # 2
            "):",                 # 3
            "    run(",           # 4
            "        value,",     # 5
            "    )",              # 6
            "    else_branch(",   # 7
            "        value,",     # 8
            "    )",              # 9
        ]
        changed = {"ci/tool.py": set(range(1, 10))}
        coverage = {
            "ci/tool.py": {
                1: gate.LineCov(count=1),
                4: gate.LineCov(count=1),
                7: gate.LineCov(count=0),
            }
        }
        report = gate.evaluate(changed, coverage, {"ci/tool.py": source}, 85)
        self.assertEqual(report.unmeasured, 0)
        # Lines 6 and 9 hold only ")", which never counts as code.
        self.assertEqual((report.line_covered, report.line_total), (5, 7))
        self.assertIn("ci/tool.py:8 line uncovered", report.missing)
        self.assertFalse(report.ok)
        # A statement whose first line is unreported stays unmeasured, so a
        # Python file the tests never loaded still fails.
        blind = gate.evaluate(changed, {}, {"ci/tool.py": source}, 85)
        self.assertEqual(blind.unmeasured, 7)
        # A file that does not parse falls back to the text heuristic.
        broken = gate.evaluate({"ci/bad.py": {1}}, {}, {"ci/bad.py": ["def broken(:"]}, 85)
        self.assertEqual(broken.unmeasured, 1)

    def test_cpp_dereference_is_code_but_a_comment_block_is_not(self):
        self.assertTrue(gate._looks_like_code("    *out = value;"))
        self.assertFalse(gate._looks_like_code("     * continues a comment"))
        self.assertFalse(gate._looks_like_code("     *"))
        self.assertFalse(gate._looks_like_code("     */"))
        self.assertFalse(gate._looks_like_code("    ****************"))

    def evaluate_cpp(self, source: str, counts: dict[int, int]):
        """Score a fully changed C++ file of which gcov reported these lines."""
        name = "src/App/Widget.cpp"
        text = source.splitlines()
        return gate.evaluate(
            {name: set(range(1, len(text) + 1))},
            {name: {number: gate.LineCov(count=count) for number, count in counts.items()}},
            {name: text},
            85,
        )

    def test_cpp_continuation_lines_share_the_result_of_their_statement(self):
        source = "void run(\n    int first)\n{\n    call(\n        first,\n        2\n    );\n}"
        report = self.evaluate_cpp(source, {1: 3, 4: 3})
        self.assertTrue(report.ok, report.missing)
        self.assertEqual((report.line_covered, report.line_total), (5, 5))
        report = self.evaluate_cpp(source, {1: 3, 4: 0})
        self.assertFalse(report.ok)
        self.assertEqual((report.line_covered, report.line_total, report.unmeasured), (2, 5, 0))
        self.assertIn("src/App/Widget.cpp:5 line uncovered", report.missing)

    def test_cpp_declarations_need_no_measurement(self):
        report = self.evaluate_cpp("class Widget\n{\n    int value {0};\n    void run();\n};", {})
        self.assertTrue(report.ok, report.missing)
        self.assertEqual(report.line_total, 0)

    def test_final_class_declarations_need_no_measurement(self):
        source = (
            'class [[deprecated("Use Result")]] Widget final\n'
            "{\n"
            "    Widget() = default;\n"
            "    Widget(const Widget&) = delete;\n"
            "    int value;\n"
            "    void run();\n"
            "    virtual struct Result result() const final\n"
            "    {\n"
            "        return makeResult();\n"
            "    }\n"
            "};"
        )
        passing = self.evaluate_cpp(source, {7: 1, 9: 1})
        self.assertTrue(passing.ok, passing.missing)
        self.assertEqual((passing.line_covered, passing.line_total, passing.unmeasured), (2, 2, 0))
        failing = self.evaluate_cpp(source, {7: 1, 9: 0})
        self.assertFalse(failing.ok)
        self.assertEqual(failing.missing, ("src/App/Widget.cpp:9 line uncovered",))

    def test_cpp_variable_is_skipped_only_in_a_measured_block(self):
        source = "void run()\n{\n    int value;\n    read(value);\n}"
        self.assertTrue(self.evaluate_cpp(source, {1: 1, 4: 1}).ok)
        report = self.evaluate_cpp(source, {})
        self.assertFalse(report.ok)
        self.assertEqual(report.unmeasured, 3)

    def test_cpp_code_that_was_never_compiled_stays_missing(self):
        # A template that no test instantiates, beside a function that ran.
        source = "template<typename T>\nT twice(T value)\n{\n    return value + value;\n}\nvoid run()\n{\n}"
        report = self.evaluate_cpp(source, {6: 1})
        self.assertFalse(report.ok)
        self.assertEqual(report.unmeasured, 3)
        self.assertIn("src/App/Widget.cpp:4 unmeasured line", report.missing)

    def test_partial_branch_coverage_fails_and_truncates_the_report(self):
        changed = {"src/App/Widget.cpp": set(range(1, 50))}
        coverage = {
            "src/App/Widget.cpp": {
                number: gate.LineCov(count=0, branches=[1, 0]) for number in range(1, 50)
            }
        }
        report = gate.evaluate(changed, coverage, {}, 85)
        self.assertFalse(report.ok)
        text = gate.format_report(report, 85)
        self.assertIn("FAIL", text)
        self.assertIn("more", text)

    def test_empty_change_passes(self):
        report = gate.evaluate({}, {}, {}, 85)
        self.assertTrue(report.ok)
        self.assertIn("n/a", gate.format_report(report))


class ScoringScopeTests(unittest.TestCase):
    def test_test_files_are_known_by_name_and_directory(self):
        for name in (
            "ci/woodpecker/test_check_diff_coverage.py",
            ".github/scripts/test_run_gui_tests.py",
            "src/Mod/Part/TestPartApp.py",
            "src/Mod/Part/parttests/regression.py",
            "src/Mod/Fem/femtest/app/support.py",
            "src/Mod/OpenSCAD/OpenSCADTest/app/check.py",
            "src/Mod/Sketcher/SketcherTests/helper.py",
            "tests/src/App/Document.cpp",
            "src/App/widget_test.cpp",
            "src/conftest.py",
        ):
            self.assertTrue(gate.is_test_file(name), name)
        for name in (
            ".github/scripts/run_gui_tests.py",
            "ci/woodpecker/check-diff-coverage.py",
            "src/App/Document.cpp",
            "src/Base/Tester.py",
            "src/Tools/testing.py",
            "tools/latest/build.py",
            "src/fastest/path.cpp",
        ):
            self.assertFalse(gate.is_test_file(name), name)
        self.assertEqual(gate.group_of("src/App/Document.cpp"), "freecad")
        self.assertEqual(gate.group_of("ci/woodpecker/build_cache.py"), "tooling")
        self.assertEqual(gate.group_of(".github/scripts/run_gui_tests.py"), "tooling")

    def test_each_group_must_reach_the_threshold_on_its_own(self):
        # 20 covered tooling lines would lift 1 uncovered FreeCAD line to 95%
        # in one pool. Scored apart, FreeCAD fails.
        changed = {"src/App/New.cpp": {1}, "ci/tool.py": set(range(1, 21))}
        coverage = {
            "src/App/New.cpp": {1: gate.LineCov(0, [])},
            "ci/tool.py": {n: gate.LineCov(1, []) for n in range(1, 21)},
        }
        result = gate.evaluate_gate(changed, coverage, {}, 85)
        reports = dict(result.groups)
        self.assertFalse(result.ok)
        self.assertFalse(reports["freecad"].ok)
        self.assertTrue(reports["tooling"].ok)
        self.assertTrue(gate.format_gate(result, 85).endswith("FAIL (freecad)"))
        # Lines at 100% do not excuse branches below the threshold.
        coverage["src/App/New.cpp"] = {1: gate.LineCov(1, [1, 0])}
        result = gate.evaluate_gate(changed, coverage, {}, 85)
        self.assertFalse(result.ok)
        self.assertEqual(dict(result.groups)["freecad"].branch_total, 2)
        # And the reverse: covered FreeCAD code does not lift weak tooling.
        coverage["src/App/New.cpp"] = {1: gate.LineCov(1, [1, 1])}
        coverage["ci/tool.py"][20] = gate.LineCov(1, [1, 0, 0, 0])
        result = gate.evaluate_gate(changed, coverage, {}, 85)
        self.assertEqual([g for g, r in result.groups if not r.ok], ["tooling"])
        coverage["ci/tool.py"][20] = gate.LineCov(1, [1, 1, 1, 1])
        result = gate.evaluate_gate(changed, coverage, {}, 85)
        self.assertTrue(result.ok)
        self.assertTrue(gate.format_gate(result, 85).endswith("PASS"))

    def test_test_files_are_listed_but_not_scored(self):
        changed = {"ci/tool.py": {1}, "ci/test_tool.py": {1, 2, 3}}
        coverage = {"ci/tool.py": {1: gate.LineCov(1, [])}}
        result = gate.evaluate_gate(changed, coverage, {}, 85)
        self.assertTrue(result.ok)
        self.assertEqual(result.tests, (("ci/test_tool.py", 3),))
        self.assertEqual(dict(result.groups)["tooling"].line_total, 1)
        text = gate.format_gate(result, 85)
        self.assertIn("1 test files (3 changed lines) were run, not scored", text)
        self.assertIn("ci/test_tool.py: 3 lines", text)

    def test_failed_group_reports_file_totals_before_truncated_details(self):
        changed = {
            "src/App/Many.cpp": set(range(1, 51)),
            "src/App/Later.cpp": {1},
            "src/App/Covered.cpp": {1},
            "tests/src/App/Test.cpp": {1},
            "ci/tool.py": {1},
        }
        coverage = {
            "src/App/Many.cpp": {n: gate.LineCov(0, []) for n in range(1, 51)},
            "src/App/Later.cpp": {1: gate.LineCov(1, [1, 0, 0])},
            "src/App/Covered.cpp": {1: gate.LineCov(1, [])},
            "ci/tool.py": {1: gate.LineCov(1, [])},
        }
        result = gate.evaluate_gate(changed, coverage, {}, 85)
        text = gate.format_gate(result, 85)
        self.assertIn("src/App/Later.cpp: lines 1/1 (100.0%) branches 1/3 (33.3%)", text)
        self.assertIn("src/App/Many.cpp: lines 0/50 (0.0%) branches 0/0 (n/a)", text)
        self.assertLess(text.index("  src/App/Later.cpp:"), text.index("  src/App/Many.cpp:"))
        self.assertNotIn("  src/App/Covered.cpp:", text)
        self.assertNotIn("  tests/src/App/Test.cpp: lines", text)
        self.assertNotIn("changed files with missing coverage [tooling]", text)
        self.assertIn("... 11 more", text)
        self.assertTrue(text.endswith("FAIL (freecad)"))

    def test_missing_data_is_unmeasured_in_every_group(self):
        changed = {"src/App/New.cpp": {1, 2}, "ci/tool.py": {1}}
        sources = {
            "src/App/New.cpp": ["// comment", "int live() { return 1; }"],
            "ci/tool.py": ["value = 1"],
        }
        result = gate.evaluate_gate(changed, {}, sources, 85)
        reports = dict(result.groups)
        self.assertFalse(result.ok)
        self.assertEqual(reports["freecad"].unmeasured, 1)
        self.assertEqual(reports["tooling"].unmeasured, 1)
        # Without the source text, no line can be shown to be non-code.
        blind = dict(gate.evaluate_gate(changed, {}, {}, 85).groups)
        self.assertEqual(blind["freecad"].unmeasured, 2)

    def test_gcov_drops_only_exception_edges(self):
        # Output of gcc 13.3 (the CI image) for: a call that may throw (12),
        # an explicit `if (...) throw` (13), and a catch clause (14).
        payload = {
            "files": [{
                "file": "src/App/Widget.cpp",
                "lines": [
                    {"line_number": 12, "count": 1, "branches": [
                        {"count": 1, "throw": False, "fallthrough": True},
                        {"count": 0, "throw": True, "fallthrough": False},
                    ]},
                    {"line_number": 13, "count": 1, "branches": [
                        {"count": 0, "throw": False, "fallthrough": True},
                        {"count": 1, "throw": False, "fallthrough": False},
                    ]},
                    {"line_number": 14, "count": 0, "branches": [
                        {"count": 0, "throw": False, "fallthrough": True},
                        {"count": 0, "throw": False, "fallthrough": False},
                    ]},
                    # No flag (older gcov): keep the branch.
                    {"line_number": 15, "count": 1, "branches": [{"count": 0}]},
                ],
            }]
        }
        lines = gate.load_gcov_json(payload)["src/App/Widget.cpp"]
        self.assertEqual(lines[12].branches, [1])
        self.assertEqual(lines[13].branches, [0, 1])
        self.assertEqual(lines[14].branches, [0, 0])
        self.assertEqual(lines[15].branches, [0])
        report = gate.evaluate({"src/App/Widget.cpp": {12, 13, 14, 15}}, {"src/App/Widget.cpp": lines}, {}, 85)
        self.assertIn("src/App/Widget.cpp:14 line uncovered", report.missing)
        self.assertEqual((report.branch_covered, report.branch_total), (2, 6))


class NinjaAndCompileTests(unittest.TestCase):
    def test_instrumented_library_selects_both_qt_and_google_tests(self):
        with tempfile.TemporaryDirectory() as tmp:
            build = Path(tmp)
            (build / "tests").mkdir()
            edges = {}
            for name in ("Gui_tests_run", "PropertyItem_Tests_run", "Other_Tests_run"):
                output = f"tests/{name}"
                (build / output).touch()
                library = "libOther.so" if name == "Other_Tests_run" else "libFreeCADGui.so"
                edges[output] = gate.NinjaEdge(output, "LINK", ["main.o"], {}, [library])
            binaries = gate.relevant_test_binaries(build, edges, ["lib/libFreeCADGui.so"], set())
            self.assertCountEqual([path.name for path in binaries], ["Gui_tests_run", "PropertyItem_Tests_run"])

    def test_native_runner_uses_each_framework_and_checks_results(self):
        build = Path("/build")
        qt = build / "tests" / "PropertyItem_Tests_run"
        gtest = build / "tests" / "App_tests_run"
        env = {"PATH": "/bin", "QT_QPA_PLATFORM": "xcb"}
        with mock.patch.object(gate, "_run") as run:
            run.return_value = subprocess.CompletedProcess([], 0, "Totals: 5 passed, 0 failed, 1 skipped\n", "")
            self.assertEqual(gate.run_native_test(qt, build, env), 3)
            self.assertEqual(run.call_args.args[0], [str(qt)])
            self.assertEqual(run.call_args.kwargs["cwd"], build)
            self.assertEqual(run.call_args.kwargs["env"]["QT_QPA_PLATFORM"], "offscreen")
            for summary in ("", "Totals: 2 passed, 0 failed, 0 skipped", "Totals: 5 passed, 1 failed, 0 skipped"):
                run.return_value = subprocess.CompletedProcess([], 0, summary, "")
                self.assertEqual(gate.run_native_test(qt, build, env), 0)
            run.return_value = subprocess.CompletedProcess([], 0, "[==========] 4 tests from 1 test suite ran.", "")
            self.assertEqual(gate.run_native_test(gtest, build, env), 4)
            self.assertEqual(run.call_args.args[0], [str(gtest), "--gtest_brief=1"])
            self.assertEqual(run.call_args.kwargs["cwd"], Path("/tmp"))
            self.assertEqual(run.call_args.kwargs["env"]["PATH"].split(os.pathsep)[0], str(gtest.parent))
            self.assertEqual(env, {"PATH": "/bin", "QT_QPA_PLATFORM": "xcb"})
            run.return_value = subprocess.CompletedProcess([], 0, "Totals: 5 passed, 0 failed, 0 skipped", "Coin error")
            with self.assertRaises(ValueError):
                gate.run_native_test(qt, build, env)

    def test_ninja_expansion_rewrites_objects_and_output(self):
        text = """
rule CXX
  command = ccache /usr/bin/g++ $DEFINES $FLAGS -MF $DEP_FILE -o $out -c $in
rule LINK
  command = /usr/bin/g++ -shared -o $TARGET_FILE $in $LINK_LIBRARIES && $POST_BUILD
build src/App/Widget.cpp.o: CXX src/App/Widget.cpp
  DEFINES = -DNAME=\\"widget\\"
  FLAGS = -std=c++23
  DEP_FILE = src/App/Widget.cpp.o.d
build lib/libwidget.so: LINK src/App/Widget.cpp.o
  TARGET_FILE = lib/libwidget.so
  LINK_LIBRARIES = -lm
  POST_BUILD = :
"""
        rules, edges = gate.parse_ninja(text)
        compile = edges["src/App/Widget.cpp.o"]
        command = gate.coverage_link_command(compile, rules, {}, compile.output)
        argv = gate.compile_with_coverage(command, Path("/tmp/cov/Widget.cpp.o"))
        self.assertIn("--coverage", argv)
        self.assertEqual(argv[argv.index("-o") + 1], "/tmp/cov/Widget.cpp.o")
        self.assertEqual(argv[argv.index("-MF") + 1], "/tmp/cov/Widget.cpp.o.d")
        linked = gate.coverage_link_command(
            edges["lib/libwidget.so"],
            rules,
            {"src/App/Widget.cpp.o": "/tmp/cov/Widget.cpp.o"},
            "/tmp/cov/libwidget.so",
        )
        self.assertIn("/tmp/cov/libwidget.so", linked)
        self.assertIn("/tmp/cov/Widget.cpp.o", linked)
        self.assertNotIn("src/App/Widget.cpp.o", linked)
        spaced = (
            "rule CXX\n"
            "  command = ${LAUNCHER}/usr/bin/g++ -c -o $out $in\n"
            "build src/App/Widget.cpp.o: CXX src/App/Widget.cpp\n"
            "  LAUNCHER = ccache \n"
        )
        rules, edges = gate.parse_ninja(spaced)
        command = gate.coverage_link_command(edges["src/App/Widget.cpp.o"], rules, {}, "src/App/Widget.cpp.o")
        self.assertTrue(command.startswith("ccache /usr/bin/g++"), command)
        linked = gate.with_coverage_link(": && /usr/bin/g++ -shared -o liba.so a.o && :")
        self.assertIn("/usr/bin/g++ --coverage -shared -o liba.so a.o && :", linked)

    def test_unclosed_ninja_variable_is_rejected(self):
        with self.assertRaises(ValueError):
            gate._expand_ninja("${UNCLOSED", {})

    def test_compile_command_rejects_an_unknown_compiler_and_a_missing_output(self):
        with self.assertRaises(ValueError):
            gate.compile_with_coverage("/usr/bin/python3 -c pass", Path("out.o"))
        with self.assertRaises(ValueError):
            gate.compile_with_coverage("", Path("out.o"))
        with self.assertRaises(ValueError):
            gate.compile_with_coverage("g++ -c file.cpp", Path("out.o"))
        argv = gate.compile_with_coverage("clang++ -c file.cpp -o out.o", Path("/tmp/out.o"))
        self.assertIn("--coverage", argv)
        self.assertNotIn("-fprofile-update=atomic", argv)
        with self.assertRaises(ValueError):
            gate.coverage_link_command(gate.NinjaEdge("a.o", "MISSING", [], {}), {}, {}, "out")

    def test_instrumentation_targets_include_the_matching_test_tu(self):
        wanted = gate.instrumentation_targets({
            "src/App/Widget.cpp",
            "src/Base/Writer.h",
        })
        self.assertIn("src/App/Widget.cpp", wanted)
        self.assertIn("src/Base/Writer.cpp", wanted)
        self.assertNotIn("tests/src/Base/Writer.cpp", wanted)

    def test_link_filter_keeps_real_linker_rules_only(self):
        edges = {
            "lib/libwidget.so": gate.NinjaEdge("lib/libwidget.so", "LINK", ["src/App/Widget.cpp.o"], {}),
            "src/App/Widget.cpp.o": gate.NinjaEdge("src/App/Widget.cpp.o", "CXX", ["src/App/Widget.cpp"], {}),
            "phony": gate.NinjaEdge("phony", "PHONY", ["src/App/Widget.cpp.o"], {}),
        }
        rules = {"LINK": "g++ -shared -o $TARGET_FILE $in", "CXX": "g++ -c -o $out $in", "PHONY": ":"}
        found = gate._link_edges_for_objects(edges, rules, {"src/App/Widget.cpp.o"})
        self.assertEqual([edge.output for edge in found], ["lib/libwidget.so"])


class CliTests(unittest.TestCase):
    def test_diff_file_cli_fails_below_threshold(self):
        with tempfile.TemporaryDirectory() as tmp_name:
            tmp = Path(tmp_name)
            diff = tmp / "change.diff"
            diff.write_text(DIFF, encoding="utf-8")
            gcov = tmp / "gcov.json"
            gcov.write_text(json.dumps({
                "files": [{
                    "file": "src/App/Widget.cpp",
                    "lines": [
                        {"line_number": 11, "count": 1, "branches": []},
                        {"line_number": 12, "count": 1, "branches": [{"count": 1}, {"count": 0}]},
                        {"line_number": 13, "count": 0, "branches": []},
                    ],
                }]
            }), encoding="utf-8")
            status = gate.main(["--diff-file", str(diff), "--gcov-json", str(gcov), "--threshold", "85"])
            self.assertEqual(status, 1)
            passing = tmp / "pass.json"
            passing.write_text(json.dumps({
                "files": [{
                    "file": "src/App/Widget.cpp",
                    "lines": [
                        {"line_number": 11, "count": 1, "branches": []},
                        {"line_number": 12, "count": 1, "branches": [{"count": 1}, {"count": 1}]},
                        {"line_number": 13, "count": 1, "branches": []},
                        {"line_number": 14, "count": 1, "branches": []},
                    ],
                }]
            }), encoding="utf-8")
            self.assertEqual(gate.main(["--diff-file", str(diff), "--gcov-json", str(passing)]), 0)
            llvm = tmp / "llvm.json"
            llvm.write_text(json.dumps({
                "files": [{
                    "filename": "src/App/Widget.cpp",
                    "segments": [
                        [11, 1, 1, True],
                        [12, 1, 1, True],
                        [13, 1, 1, True],
                        [14, 1, 1, True],
                    ],
                    "branches": [[12, 1, 12, 8, 1, 1]],
                }]
            }), encoding="utf-8")
            self.assertEqual(gate.main(["--diff-file", str(diff), "--llvm-json", str(llvm)]), 0)

    def test_diff_file_requires_a_coverage_input(self):
        with tempfile.TemporaryDirectory() as tmp_name:
            diff = Path(tmp_name) / "change.diff"
            diff.write_text(DIFF, encoding="utf-8")
            with self.assertRaises(SystemExit):
                gate.main(["--diff-file", str(diff)])

    def test_cli_requires_a_mode(self):
        with self.assertRaises(SystemExit):
            gate.main([])

    def test_gzip_loader_reads_gcov_payloads(self):
        import gzip
        with tempfile.TemporaryDirectory() as tmp_name:
            path = Path(tmp_name) / "data.gcov.json.gz"
            path.write_bytes(gzip.compress(b'{"files":[{"file":"src/App/Widget.cpp","lines":[{"line_number":11,"count":1,"branches":[]}]}]}'))
            loaded = gate.load_gcov_json(gate.load_json_path(path), known={"src/App/Widget.cpp"})
            self.assertEqual(loaded["src/App/Widget.cpp"][11].count, 1)
            with self.assertRaises(ValueError):
                raw = Path(tmp_name) / "bad.json"
                raw.write_text("[1]", encoding="utf-8")
                gate.load_json_path(raw)


class ToolSmokeTests(unittest.TestCase):
    def make_isolated_multiconfig_fixture(self, root: Path) -> str:
        fixture = root / "tests" / "multiconfig" / "fixture"
        fixture.mkdir(parents=True)
        (root / "cMake").mkdir()
        shutil.copy2(
            _SCRIPT.parents[2] / "cMake" / "FreeCadMacros.cmake",
            root / "cMake" / "FreeCadMacros.cmake",
        )
        (fixture / "CMakeLists.txt").write_text(
            "cmake_minimum_required(VERSION 3.22)\n"
            "project(FreeCADMultiConfigPaths C)\n"
            'include("${FREECAD_SOURCE_DIR}/cMake/FreeCadMacros.cmake")\n'
            "add_executable(probe main.c)\n"
            "SET_BIN_DIR(probe FreeCADCmd)\n"
            "add_library(core SHARED main.c)\n"
            "SET_BIN_DIR(core FreeCADApp)\n",
            encoding="utf-8",
        )
        name = "tests/multiconfig/fixture/main.c"
        (fixture / "main.c").write_text(
            "int main(void) { return 0; }\n", encoding="utf-8",
        )
        return name

    def test_isolated_multiconfig_fixture_runs_real_cmake_and_gcov(self):
        needed = ("cmake", "gcc", "gcov")
        if any(shutil.which(name) is None for name in needed):
            self.skipTest("cmake/gcc/gcov are not installed")
        with tempfile.TemporaryDirectory() as tmp_name:
            root = Path(tmp_name)
            name = self.make_isolated_multiconfig_fixture(root)
            with mock.patch.object(gate, "_run", side_effect=AssertionError("ran fixture")):
                self.assertEqual(
                    gate.run_multiconfig_fixture_coverage(
                        root, {"src/App/Widget.cpp": {1}},
                    ),
                    {},
                )
            changed = gate.measured_sources({name: {1}})
            self.assertEqual(changed, {name: {1}})
            covered = gate.run_multiconfig_fixture_coverage(root, set(changed))
            self.assertEqual(set(covered), {name})
            self.assertGreater(covered[name][1].count, 0)
            result = gate.evaluate_gate(
                changed, covered, gate._read_sources(root, changed), 85,
            )
            self.assertTrue(result.ok, gate.format_gate(result, 85))
            self.assertEqual(result.tests, ())
            reports = dict(result.groups)
            self.assertEqual(reports["tooling"].line_total, 1)
            self.assertEqual(reports["tooling"].line_covered, 1)

    def test_enforce_measures_changed_multiconfig_fixture_source(self):
        needed = ("cmake", "gcc", "gcov", "git")
        if any(shutil.which(name) is None for name in needed):
            self.skipTest("cmake/gcc/gcov/git are not installed")
        old = os.environ.pop("CI_COMMIT_TARGET_BRANCH", None)
        try:
            with tempfile.TemporaryDirectory() as tmp_name:
                root = Path(tmp_name)
                _git_repo(root)
                fixture = root / "tests" / "multiconfig" / "fixture"
                fixture.mkdir(parents=True)
                (root / "cMake").mkdir()
                shutil.copy2(
                    _SCRIPT.parents[2] / "cMake" / "FreeCadMacros.cmake",
                    root / "cMake" / "FreeCadMacros.cmake",
                )
                (fixture / "CMakeLists.txt").write_text(
                    "cmake_minimum_required(VERSION 3.22)\n"
                    "project(FreeCADMultiConfigPaths C)\n"
                    'include("${FREECAD_SOURCE_DIR}/cMake/FreeCadMacros.cmake")\n'
                    "add_executable(probe main.c)\n"
                    "SET_BIN_DIR(probe FreeCADCmd)\n",
                    encoding="utf-8",
                )
                _commit(root, "base fixture")
                (fixture / "main.c").write_text(
                    "int main(void) { return 0; }\n", encoding="utf-8",
                )
                _commit(root, "fixture source")
                out = io.StringIO()
                with contextlib.redirect_stdout(out):
                    status = gate.enforce(root, root / "build/debug", 85, 1)
                self.assertEqual(status, 0, out.getvalue())
                self.assertIn(
                    "diff-line coverage [tooling]: lines 1/1 (100.0%)",
                    out.getvalue(),
                )
                self.assertNotIn("test files", out.getvalue())
        finally:
            if old is not None:
                os.environ["CI_COMMIT_TARGET_BRANCH"] = old

    def test_isolated_multiconfig_fixture_fails_closed(self):
        needed = ("cmake", "gcc", "gcov")
        if any(shutil.which(name) is None for name in needed):
            self.skipTest("cmake/gcc/gcov are not installed")
        with tempfile.TemporaryDirectory() as tmp_name:
            root = Path(tmp_name)
            name = self.make_isolated_multiconfig_fixture(root)
            fixture = root / "tests" / "multiconfig" / "fixture"
            cmake_lists = fixture / "CMakeLists.txt"
            original = cmake_lists.read_text(encoding="utf-8")
            cmake_lists.unlink()
            with self.assertRaisesRegex(RuntimeError, "no CMake fixture"):
                gate.run_multiconfig_fixture_coverage(root, {name})
            cmake_lists.write_text(original, encoding="utf-8")
            real_run = gate._run

            def skip_probe(command, cwd=None, env=None, merge_output=False):
                if (
                    isinstance(command, list) and len(command) == 1
                    and Path(command[0]).name == "FreeCADCmd"
                ):
                    return subprocess.CompletedProcess(command, 0, "", "")
                return real_run(
                    command, cwd=cwd, env=env, merge_output=merge_output,
                )

            with mock.patch.object(gate, "_run", side_effect=skip_probe):
                with self.assertRaisesRegex(RuntimeError, "no \\.gcda files"):
                    gate.run_multiconfig_fixture_coverage(root, {name})
            with mock.patch.object(gate, "collect_gcov_coverage", return_value={}):
                with self.assertRaisesRegex(RuntimeError, "coverage is missing"):
                    gate.run_multiconfig_fixture_coverage(root, {name})
            with mock.patch.object(gate, "_which", return_value=None):
                with self.assertRaisesRegex(RuntimeError, "needs cmake, gcc, gcov"):
                    gate.run_multiconfig_fixture_coverage(root, {name})
            with mock.patch.object(
                gate, "_run", return_value=subprocess.CompletedProcess([], 0, "", ""),
            ):
                with self.assertRaisesRegex(RuntimeError, "probe is missing"):
                    gate.run_multiconfig_fixture_coverage(root, {name})
            with mock.patch.object(
                gate, "collect_gcov_coverage",
                return_value={name: {1: gate.LineCov(0, [])}},
            ):
                with self.assertRaisesRegex(RuntimeError, "zero measured lines"):
                    gate.run_multiconfig_fixture_coverage(root, {name})
            with mock.patch.object(gate, "_which", return_value=None):
                with self.assertRaisesRegex(RuntimeError, "gcov is required"):
                    gate.collect_gcov_coverage([], root, {name})

    def test_enforce_partitions_fixture_and_main_native_coverage(self):
        fixture = "tests/multiconfig/fixture/main.c"
        native = "src/App/Widget.cpp"
        fixture_cov = {fixture: {1: gate.LineCov(1, [])}}
        native_cov = {native: {1: gate.LineCov(1, [])}}
        with tempfile.TemporaryDirectory() as tmp_name:
            root = Path(tmp_name)
            build = root / "build"
            with mock.patch.object(gate, "detect_git_base", return_value="base"), \
                    mock.patch.object(gate, "git_diff", return_value=""), \
                    mock.patch.object(
                        gate, "parse_added_lines",
                        return_value={fixture: {1}, native: {1}},
                    ), \
                    mock.patch.object(
                        gate, "run_multiconfig_fixture_coverage",
                        return_value=fixture_cov,
                    ) as fixture_run, \
                    mock.patch.object(
                        gate, "run_cpp_coverage", return_value=native_cov,
                    ) as native_run:
                self.assertEqual(gate.enforce(root, build, 85, 1), 0)
            fixture_run.assert_called_once_with(root, {fixture})
            native_run.assert_called_once_with(root, build, {native}, 1)
            with mock.patch.object(gate, "detect_git_base", return_value="base"), \
                    mock.patch.object(gate, "git_diff", return_value=""), \
                    mock.patch.object(
                        gate, "parse_added_lines", return_value={native: {1}},
                    ), \
                    mock.patch.object(
                        gate, "run_multiconfig_fixture_coverage",
                        side_effect=AssertionError("measured isolated fixture"),
                    ), \
                    mock.patch.object(
                        gate, "run_cpp_coverage", return_value=native_cov,
                    ) as native_run:
                self.assertEqual(gate.enforce(root, build, 85, 1), 0)
            native_run.assert_called_once_with(root, build, {native}, 1)

    def test_smoke_tools_when_the_compilers_are_installed(self):
        needed = ("g++", "gcov", "clang++", "llvm-cov")
        if any(shutil.which(name) is None for name in needed):
            self.skipTest("gcov/llvm-cov toolchain is not installed")
        try:
            import coverage  # noqa: F401
        except ImportError:
            self.skipTest("coverage.py is not installed")
        gate.smoke_tools()
        self.assertEqual(gate.main(["--smoke-tools"]), 0)

    def test_cpp_coverage_on_a_tiny_ninja_build(self):
        if shutil.which("g++") is None or shutil.which("gcov") is None:
            self.skipTest("g++/gcov are not installed")
        with tempfile.TemporaryDirectory() as tmp_name:
            root = Path(tmp_name)
            source = root / "src" / "App" / "Widget.cpp"
            source.parent.mkdir(parents=True)
            source.write_text(
                "int branch(int value) {\n"
                "  if (value > 0)\n"
                "    return 1;\n"
                "  return 0;\n"
                "}\n"
                "extern \"C\" int printf(const char*, ...);\n"
                "int main(int, char**) {\n"
                "  printf(\"[==========] 1 test from 1 test suite ran.\\n\");\n"
                "  return branch(1) == 1 && branch(-1) == 0 ? 0 : 1;\n"
                "}\n",
                encoding="utf-8",
            )
            build = root / "build"
            build.mkdir()
            (build / "build.ninja").write_text(
                "rule CXX\n"
                "  command = g++ $FLAGS -o $out -c $in\n"
                "rule LINKSO\n"
                "  command = g++ -shared -o $TARGET_FILE $in\n"
                "rule LINKEXE\n"
                "  command = g++ -o $TARGET_FILE $in\n"
                f"build src/App/Widget.cpp.o: CXX {source}\n"
                "  FLAGS = -std=c++17 -fPIC\n"
                "build lib/libFreeCADApp.so: LINKSO src/App/Widget.cpp.o\n"
                "build tests/App_tests_run: LINKEXE src/App/Widget.cpp.o\n",
                encoding="utf-8",
            )
            rules, edges = gate.load_ninja_build(build)
            self.assertIn("CXX", rules)
            self.assertIn("src/App/Widget.cpp.o", edges)
            covered = gate.run_cpp_coverage(root, build, {"src/App/Widget.cpp"}, jobs=0)
            line = covered["src/App/Widget.cpp"][2]
            self.assertGreater(line.count, 0)
            self.assertGreaterEqual(len(line.branches), 2)
            self.assertTrue(all(count > 0 for count in line.branches))
            with self.assertRaises(RuntimeError):
                gate.run_cpp_coverage(root, build, {"src/App/Missing.cpp"}, jobs=1)
            included = build / "CMakeFiles"
            included.mkdir()
            (included / "rules.ninja").write_text("rule EXTRA\n  command = echo extra\n", encoding="utf-8")
            (build / "build.ninja").write_text(
                (build / "build.ninja").read_text(encoding="utf-8") + "include CMakeFiles/rules.ninja\n",
                encoding="utf-8",
            )
            rules, _edges = gate.load_ninja_build(build)
        self.assertEqual(rules["EXTRA"], "echo extra")

    def test_a_library_opened_by_path_is_the_instrumented_copy(self):
        if shutil.which("g++") is None or shutil.which("gcov") is None:
            self.skipTest("g++/gcov are not installed")
        with tempfile.TemporaryDirectory() as tmp_name:
            root = Path(tmp_name)
            source = root / "src" / "Mod" / "Part" / "App" / "Widget.cpp"
            source.parent.mkdir(parents=True)
            source.write_text(
                "static int calls = 0;\n"
                "extern \"C\" int touch(int value) {\n"
                "  if (value > 1)\n"
                "    return ++calls + 100;\n"
                "  return ++calls;\n"
                "}\n",
                encoding="utf-8",
            )
            build = root / "build"
            module = build / "Mod" / "Part" / "Part.so"
            module.parent.mkdir(parents=True)
            (build / "tests").mkdir()
            # Like `import Part`: the library that is already linked is opened by its path.
            main = root / "main.cpp"
            main.write_text(
                "#include <dlfcn.h>\n"
                "#include <cstdio>\n"
                "extern \"C\" int touch(int);\n"
                "int main() {\n"
                "  int linked = touch(1);\n"
                f"  void* lib = dlopen(\"{module}\", RTLD_NOW);\n"
                "  if (!lib || !dlopen(\"libm.so.6\", RTLD_NOW) || dlopen(\"/no/such.so\", RTLD_NOW))\n"
                "    return 3;\n"
                "  auto opened = reinterpret_cast<int (*)(int)>(dlsym(lib, \"touch\"));\n"
                "  int second = opened(2);\n"
                "  std::printf(\"[==========] 1 test from 1 test suite ran.\\n\");\n"
                "  return linked == 1 && second == 102 ? 0 : 4;\n"
                "}\n",
                encoding="utf-8",
            )
            binary = build / "tests" / "Part_tests_run"
            for command in (
                ["g++", "-shared", "-fPIC", "-Wl,-soname,Part.so", "-o", str(module), str(source)],
                ["g++", "-o", str(binary), str(main), str(module), "-ldl",
                 f"-Wl,--enable-new-dtags,-rpath,{module.parent}"],
            ):
                subprocess.run(command, check=True)
            (build / "build.ninja").write_text(
                "rule CXX\n"
                "  command = g++ $FLAGS -o $out -c $in\n"
                "rule LINKSO\n"
                "  command = g++ -shared -Wl,-soname,Part.so -o $TARGET_FILE $in\n"
                f"build src/Mod/Part/App/Widget.cpp.o: CXX {source}\n"
                "  FLAGS = -std=c++17 -fPIC\n"
                "build Mod/Part/Part.so: LINKSO src/Mod/Part/App/Widget.cpp.o\n",
                encoding="utf-8",
            )
            name = "src/Mod/Part/App/Widget.cpp"
            covered = gate.run_cpp_coverage(root, build, {name}, jobs=1)
            # Line 4 only runs through the path that was opened.
            self.assertEqual(covered[name][4].count, 1)
            self.assertTrue(all(count > 0 for count in covered[name][3].branches))

    def test_relinked_programs_and_suites_run_from_a_copy_of_the_build_tree(self):
        if shutil.which("g++") is None or shutil.which("gcov") is None:
            self.skipTest("g++/gcov are not installed")
        with tempfile.TemporaryDirectory() as tmp_name:
            root = Path(tmp_name)
            test = root / "tests" / "src" / "App" / "Widget.cpp"
            library = root / "src" / "Mod" / "Import" / "App" / "Reader.cpp"
            for path in (test, library):
                path.parent.mkdir(parents=True)
            # Like a FreeCAD test program: the data lies next to the program's own directory.
            test.write_text(
                "#include <cstdio>\n"
                "#include <filesystem>\n"
                "int main() {\n"
                "  auto home = std::filesystem::read_symlink(\"/proc/self/exe\").parent_path().parent_path();\n"
                "  if (!std::filesystem::exists(home / \"tests\" / \"data\" / \"model.txt\"))\n"
                "    return 5;\n"
                "  std::puts(\"[==========] 1 test from 1 test suite ran.\");\n"
                "  return 0;\n"
                "}\n",
                encoding="utf-8",
            )
            library.write_text(
                "extern \"C\" int read_part(int value) {\n"
                "  return value + 1;\n"
                "}\n",
                encoding="utf-8",
            )
            build = root / "build"
            module = build / "Mod" / "Import"
            for path in (module, build / "tests" / "data", build / "bin"):
                path.mkdir(parents=True)
            (build / "tests" / "data" / "model.txt").write_text("model", encoding="utf-8")
            (module / "Init.py").write_text(
                "import FreeCAD\n"
                "# FreeCAD.__unit_test__ += [\"TestDisabled\"]\n"
                "FreeCAD.__unit_test__ += [\"TestReader\"]\n",
                encoding="utf-8",
            )
            command = root / "command.cpp"
            command.write_text(
                "#include <cstdio>\n"
                "#include <cstdlib>\n"
                "#include <cstring>\n"
                "#include <dlfcn.h>\n"
                "int main(int argc, char** argv) {\n"
                "  if (argc != 3 || std::strcmp(argv[2], \"TestReader\") || !std::getenv(\"FREECAD_USER_HOME\"))\n"
                "    return 3;\n"
                f"  void* lib = dlopen(\"{module / 'Import.so'}\", RTLD_NOW);\n"
                "  if (!lib || reinterpret_cast<int (*)(int)>(dlsym(lib, \"read_part\"))(1) != 2)\n"
                "    return 4;\n"
                "  std::fputs(\"Ran 2 tests in 0.001s\\n\\nOK (skipped=1)\\n\", stderr);\n"
                "}\n",
                encoding="utf-8",
            )
            program = build / "tests" / "App_tests_run"
            for arguments in (
                ["-shared", "-fPIC", "-o", str(module / "Import.so"), str(library)],
                ["-std=c++17", "-o", str(build / "bin" / "FreeCADCmd"), str(command), "-ldl"],
                ["-std=c++17", "-o", str(program), str(test)],
            ):
                subprocess.run(["g++", *arguments], check=True)
            (build / "build.ninja").write_text(
                "rule CXX\n"
                "  command = g++ -std=c++17 -fPIC -o $out -c $in\n"
                "rule LINKSO\n"
                "  command = g++ -shared -o $TARGET_FILE $in\n"
                "rule LINKEXE\n"
                "  command = g++ -o $TARGET_FILE $in\n"
                f"build tests/Widget.cpp.o: CXX {test}\n"
                f"build src/Mod/Import/App/Reader.cpp.o: CXX {library}\n"
                "build Mod/Import/Import.so: LINKSO src/Mod/Import/App/Reader.cpp.o\n"
                "build tests/App_tests_run: LINKEXE tests/Widget.cpp.o\n",
                encoding="utf-8",
            )
            names = {"tests/src/App/Widget.cpp", "src/Mod/Import/App/Reader.cpp"}
            covered = gate.run_cpp_coverage(root, build, names, jobs=1)
            self.assertEqual(covered["tests/src/App/Widget.cpp"][7].count, 1)
            self.assertEqual(covered["src/Mod/Import/App/Reader.cpp"][2].count, 1)
            with mock.patch.object(gate, "unittest_cases_ran", return_value=0):
                with self.assertRaisesRegex(RuntimeError, "TestReader executed zero tests"):
                    gate.run_cpp_coverage(root, build, names, jobs=1)

    def test_property_use_gui_suite_is_selected_for_relevant_native_changes(self):
        with tempfile.TemporaryDirectory() as tmp_name:
            tree = Path(tmp_name)
            init = tree / "Mod" / "Test" / "InitGui.py"
            init.parent.mkdir(parents=True)
            changed = {"src/Gui/propertyeditor/PropertyEditor.cpp"}
            self.assertEqual(gate.functional_suites(tree, ["lib/libFreeCADGui.so"], changed), [])

            init.write_text("FreeCAD.__unit_test__ += ['TestCoreGuiPropertyUses']\n")
            self.assertEqual(gate.functional_suites(tree, ["lib/libFreeCADGui.so"], changed),
                             [("TestCoreGuiPropertyUses", True)])
            self.assertEqual(gate.functional_suites(tree, ["lib/libFreeCADApp.so"], changed), [])
            self.assertEqual(gate.functional_suites(tree, ["lib/libFreeCADGui.so"],
                                                     {"src/Gui/MainWindow.cpp"}), [])
            self.assertEqual(gate.functional_suites(tree, ["lib/libFreeCADGui.so"]), [])

            init.write_text("FreeCAD.__unit_test__ += []\n")
            (init.parent / "TestCoreGuiPropertyUses.py").write_text("# dedicated functional suite\n")
            with self.assertRaisesRegex(RuntimeError, "core GUI coverage suite is not registered"):
                gate.functional_suites(tree, ["lib/libFreeCADGui.so"], changed)

    def test_view_proxy_gui_suite_is_selected_for_relevant_native_changes(self):
        with tempfile.TemporaryDirectory() as tmp_name:
            tree = Path(tmp_name)
            init = tree / "Mod" / "Test" / "InitGui.py"
            init.parent.mkdir(parents=True)
            init.write_text("FreeCAD.__unit_test__ += ['TestViewProxyPersistenceGui']\n")
            for source in ("src/App/PropertyPythonObject.h",
                           "src/Gui/ViewProviderFeaturePython.cpp"):
                with self.subTest(source=source):
                    self.assertEqual(gate.functional_suites(tree, ["lib/libFreeCADGui.so"], {source}),
                                     [("TestViewProxyPersistenceGui", True)])
                    self.assertEqual(gate.functional_suites(tree, ["lib/libFreeCADApp.so"], {source}), [])
            self.assertEqual(gate.functional_suites(tree, ["lib/libFreeCADGui.so"],
                                                     {"src/Gui/MainWindow.cpp"}), [])
            self.assertEqual(gate.functional_suites(tree, ["lib/libFreeCADGui.so"]), [])
            init.write_text("FreeCAD.__unit_test__ += []\n")
            self.assertEqual(gate.functional_suites(tree, ["lib/libFreeCADGui.so"],
                                                     {"src/Gui/ViewProviderFeaturePython.cpp"}), [])
            (init.parent / "TestViewProxyPersistenceGui.py").write_text("# dedicated functional suite\n")
            with self.assertRaisesRegex(RuntimeError, "core GUI coverage suite is not registered"):
                gate.functional_suites(tree, ["lib/libFreeCADGui.so"],
                                       {"src/Gui/ViewProviderFeaturePython.cpp"})

    def test_registered_functional_suites_are_kept_with_native_tests(self):
        with tempfile.TemporaryDirectory() as tmp_name:
            tree = Path(tmp_name)
            (tree / "tests").mkdir()
            for module, stem, name in (
                ("Spreadsheet", "Spreadsheet", "TestSpreadsheetApp"),
                ("Part", "Part", "TestPartApp"),
                ("Sketcher", "Sketcher", "TestSketcherApp"),
                ("Mesh", "Mesh", "MeshTestsApp"),
                ("PartDesign", "PartDesign", "TestPartDesignApp"),
                ("TechDraw", "TechDraw", "TestTechDrawApp"),
                ("Material", "Materials", "TestMaterialsApp"),
                ("CAM", "Path", "TestCAMApp"),
                ("Assembly", "AssemblyApp", "TestAssemblyApp"),
            ):
                with self.subTest(module=module):
                    init = tree / "Mod" / module / "Init.py"
                    init.parent.mkdir(parents=True)
                    init.write_text(f"App.__unit_test__ += [{name!r}]\n", encoding="utf-8")
                    output = f"Mod/{module}/{stem}.so"
                    suite = [(name, False)]
                    self.assertEqual(gate.functional_suites(tree, [output]), suite)
                    (tree / "tests" / f"{module}_tests_run").touch()
                    self.assertEqual(gate.functional_suites(tree, [output]), suite)
            self.assertEqual(gate.functional_suites(tree, ["lib/libFreeCADBase.so"]), [])

    def test_core_app_instrumentation_selects_headless_document_cases(self):
        with tempfile.TemporaryDirectory() as tmp_name:
            tree = Path(tmp_name)
            init = tree / "Mod" / "Test" / "Init.py"
            init.parent.mkdir(parents=True)
            init.write_text("FreeCAD.__unit_test__ += ['TestBase', 'TestDocument']\n")
            outputs = ["lib/libFreeCADApp.so"]
            document_cases = [
                ("TestDocument.DocumentBasicCases", False),
                ("TestDocument.DocumentGroupCases", False),
                ("TestDocument.DocumentExpressionCases", False),
            ]
            self.assertEqual(gate.functional_suites(tree, outputs), document_cases)
            self.assertEqual(gate.functional_suites(tree, ["lib/libFreeCADBase.so"]), [])

            part_init = tree / "Mod" / "Part" / "Init.py"
            part_init.parent.mkdir(parents=True)
            part_init.write_text("App.__unit_test__ += ['TestPartApp']\n")
            self.assertEqual(
                gate.functional_suites(tree, outputs + ["Mod/Part/Part.so"]),
                document_cases + [("TestPartApp", False)],
            )
            init.write_text("FreeCAD.__unit_test__ += ['TestBase']\n")
            self.assertEqual(gate.functional_suites(tree, outputs), [])

    def test_core_transaction_coverage_selects_existing_replay_suites(self):
        with tempfile.TemporaryDirectory() as tmp_name:
            tree = Path(tmp_name)
            init = tree / "Mod" / "Test" / "Init.py"
            init.parent.mkdir(parents=True)
            init.write_text("FreeCAD.__unit_test__ += ['TestDocument']\n")
            outputs = ["lib/libFreeCADApp.so"]
            changed = {"src/App/Transactions.cpp"}
            original = gate.functional_suites(tree, outputs)
            headless = original + [("TestDocument.UndoRedoCases", False)]
            self.assertEqual(gate.functional_suites(tree, outputs, changed), headless)

            (tree / "bin").mkdir()
            (tree / "bin" / "FreeCAD").touch()
            init_gui = init.with_name("InitGui.py")
            init_gui.write_text("FreeCAD.__unit_test__ += ['TestGuiDocument']\n")
            gui_cases = [
                ("TestGuiDocument.TestGuiDocument.testNonStructuralCompatibilityUndoKeepsViewProvider", True),
                ("TestGuiDocument.TestGuiDocument.testStructuralCompatibilityRemovalUndoKeepsOneViewProvider", True),
                ("TestGuiDocument.TestGuiDocument.testFailedStructuralCompatibilityRemovalKeepsViewProvider", True),
            ]
            self.assertEqual(gate.functional_suites(tree, outputs, changed), headless + gui_cases)
            self.assertEqual(
                gate.functional_suites(tree, outputs, {"src/App/Document.h"}), headless + gui_cases
            )
            self.assertEqual(
                gate.functional_suites(tree, outputs, {"src/App/Property.cpp"}), original
            )
            self.assertEqual(gate.functional_suites(tree, ["lib/libFreeCADBase.so"], changed), [])
            init_gui.write_text("FreeCAD.__unit_test__ += []\n")
            with self.assertRaisesRegex(RuntimeError, "transaction GUI coverage suite is not registered"):
                gate.functional_suites(tree, outputs, changed)

    def test_functional_suites_cover_instrumented_app_and_gui_libraries(self):
        with tempfile.TemporaryDirectory() as tmp_name:
            tree = Path(tmp_name)
            (tree / "tests").mkdir()
            for name in ("Assembly", "AssemblyGui", "Material"):
                (tree / "tests" / f"{name}_tests_run").write_text("", encoding="utf-8")
            for module, name, text in (
                ("Assembly", "Init.py", "FreeCAD.__unit_test__ += ['TestAssemblyApp']\n"),
                ("Assembly", "InitGui.py", "FreeCAD.__unit_test__ += ['TestAssemblyGui']\n"),
                ("Material", "Init.py", "FreeCAD.__unit_test__ += ['TestMaterialsApp']\n"),
                ("Part", "Init.py", "FreeCAD.__unit_test__ += ['TestPartApp']\n"),
                ("Part", "InitGui.py",
                 "count += 1\nApp.__unit_test__ += ['TestPartGui']\nApp.__unit_test__ += ['TestPartPreview']\n"),
            ):
                (tree / "Mod" / module).mkdir(parents=True, exist_ok=True)
                (tree / "Mod" / module / name).write_text(text, encoding="utf-8")
            self.assertEqual(
                gate.functional_suites(tree, [
                    "lib/libFreeCADApp.so",
                    "tests/App_tests_run",
                    "Mod/Start/StartGui.so",
                    "Mod/Part/PartGui.so",
                    "Mod/Part/Part.so",
                    "Mod/Assembly/AssemblyApp.so",
                    "Mod/Assembly/AssemblyGui.so",
                    "Mod/Material/Materials.so",
                ]),
                [
                    ("TestAssemblyApp", False), ("TestAssemblyGui", True),
                    ("TestMaterialsApp", False), ("TestPartApp", False),
                    ("TestPartGui", True), ("TestPartPreview", True),
                ],
            )

    def test_a_gui_suite_gets_a_display_and_a_home_of_its_own(self):
        calls = []

        def run(command, cwd, env, merge_output=False):
            calls.append((command, cwd, env))
            return subprocess.CompletedProcess(command, 0, "", "Ran 3 tests in 1.5s\n\nOK\n")

        with tempfile.TemporaryDirectory() as tmp_name:
            root = Path(tmp_name)
            with mock.patch.object(gate, "_run", side_effect=run):
                self.assertEqual(gate.run_suite(root, "TestPartGui", True, {"DISPLAY": ":0"}, root / "home"), 3)
            command, cwd, env = calls[0]
            self.assertEqual(command[0], "xvfb-run")
            self.assertEqual(command[-3:], [str(root / "bin" / "FreeCAD"), "-t", "TestPartGui"])
            self.assertEqual(cwd, root)
            self.assertNotIn("DISPLAY", env)
            self.assertEqual(env["QT_QPA_PLATFORM"], "xcb")
            self.assertTrue(Path(env["FREECAD_USER_DATA"]).is_dir())

    def test_a_split_character_in_test_output_does_not_stop_a_suite(self):
        with tempfile.TemporaryDirectory() as tmp_name:
            root = Path(tmp_name)
            program = root / "FreeCADCmd"
            # A warning on stderr lands inside the three bytes of an ellipsis.
            program.write_text(
                f"#!{sys.executable}\n"
                "import os\n"
                "os.write(1, b'Importing wall (1/2)\\xe2')\n"
                "os.write(2, b'a console message\\n')\n"
                "os.write(1, b'\\x80\\xa6\\n')\n"
                "os.write(2, b'Ran 3 tests in 1.5s\\n\\nOK\\n')\n",
                encoding="utf-8",
            )
            program.chmod(0o755)
            env = {"PATH": os.environ["PATH"], "LC_ALL": "C.UTF-8"}
            self.assertEqual(gate.run_suite(root, "TestArchGui", False, env, root / "home", program=program), 3)
            # Output that is measured, not only searched, is still read strictly.
            with self.assertRaises(UnicodeDecodeError):
                gate._run(["printf", r"\342"])

    def test_unittest_cases_ran_counts_executed_tests(self):
        for output, expected in (
            ("Ran 3 tests in 0.1s\n\nOK\n", 3),
            ("Ran 1 test in 0.1s\n\nOK (skipped=1)\n", 0),
            ("Ran 4 tests in 0.1s\n\nOK (expected failures=1, skipped=2)\n", 2),
            ("no summary", 0),
        ):
            self.assertEqual(gate.unittest_cases_ran(output), expected)

    def test_the_library_redirect_needs_a_compiler(self):
        with tempfile.TemporaryDirectory() as tmp_name:
            with mock.patch.object(gate, "_which", return_value=None):
                with self.assertRaisesRegex(RuntimeError, "no C\\+\\+ compiler"):
                    gate.build_library_redirect(Path(tmp_name))

    def test_native_test_coverage_is_saved_before_immediate_exit(self):
        compiler = shutil.which("g++")
        if sys.platform != "linux" or compiler is None:
            self.skipTest("GCC and the Linux runtime loader are required")
        headers = _SCRIPT.resolve().parents[2] / "tests/src/Mod/Assembly/Gui"
        with tempfile.TemporaryDirectory() as tmp_name:
            root = Path(tmp_name)
            (root / "fixture.cpp").write_text(
                'extern "C" int fixture() { return 7; }\n', encoding="utf-8"
            )
            (root / "test.cpp").write_text(
                '#include "TestCoverage.h"\n#include <cstdlib>\n'
                'extern "C" int fixture();\n'
                'int main() { const int result = fixture(); '
                'AssemblyGui::Test::saveCoverage(); std::_Exit(result); }\n',
                encoding="utf-8",
            )
            subprocess.run(
                [compiler, "--coverage", "-fPIC", "-shared", "fixture.cpp", "-o", "libfixture.so"],
                cwd=root,
                check=True,
            )
            subprocess.run(
                [compiler, "-I", str(headers), "test.cpp", "-L.", "-lfixture",
                 "-Wl,-rpath,$ORIGIN", "-o", "native-test"],
                cwd=root,
                check=True,
            )
            env = dict(os.environ, GCOV_PREFIX=str(root / "counters"))
            command = [str(root / "native-test")]
            self.assertEqual(subprocess.run(command, env=env).returncode, 7)
            self.assertFalse(list((root / "counters").rglob("*.gcda")))

            shim = gate.build_library_redirect(root)
            preloaded = gate.coverage_run_environment(root, root, shim)
            preloaded["GCOV_PREFIX"] = env["GCOV_PREFIX"]
            self.assertEqual(subprocess.run(command, env=preloaded).returncode, 7)
            self.assertEqual(
                [path.name for path in (root / "counters").rglob("*.gcda")],
                ["libfixture.so-fixture.gcda"],
            )

            # A change in the runner alone instruments its executable, with
            # no instrumented shared libraries to register coverage counters.
            (root / "standalone.cpp").write_text(
                '#include "TestCoverage.h"\n#include <cstdlib>\n'
                'int main() { AssemblyGui::Test::saveCoverage(); std::_Exit(7); }\n',
                encoding="utf-8",
            )
            obj = root / "instrumented-test.o"
            compile_command = shlex.join(
                [compiler, "-I", str(headers), "-c", "standalone.cpp", "-o", "test.o"]
            )
            subprocess.run(gate.compile_with_coverage(compile_command, obj), cwd=root, check=True)
            subprocess.run(
                [compiler, "--coverage", str(obj), "-o", "instrumented-test"],
                cwd=root,
                check=True,
            )
            preloaded["GCOV_PREFIX"] = str(root / "instrumented-counters")
            self.assertEqual(
                subprocess.run([str(root / "instrumented-test")], env=preloaded).returncode, 7
            )
            self.assertEqual(
                {path.name for path in (root / "instrumented-counters").rglob("*.gcda")},
                {"instrumented-test.gcda"},
            )

    def test_inline_python_does_not_start_coverage(self):
        old = sys.argv
        sys.argv = ["-c"]
        try:
            exec(gate.coverage_startup_script(), {"__name__": "sitecustomize"})
        finally:
            sys.argv = old
        with tempfile.TemporaryDirectory() as tmp_name:
            root = Path(tmp_name)
            build = root / "build"
            lib = root / "lib"
            (build / "tests").mkdir(parents=True)
            lib.mkdir()
            original = build / "tests" / "App_tests_run"
            original.write_text("#!/bin/sh\nexit 0\n", encoding="utf-8")
            original.chmod(0o755)
            private = lib / "App_tests_run"
            private.write_text("#!/bin/sh\nexit 0\n", encoding="utf-8")
            private.chmod(0o755)
            (lib / "libFreeCADApp.so").write_text("so", encoding="utf-8")
            self.assertEqual(
                gate.binaries_to_run(build, lib, ["lib/libFreeCADApp.so"]),
                [original],
            )
            original.unlink()
            self.assertEqual(gate.binaries_to_run(build, lib, ["lib/libFreeCADApp.so"]), [private])

    def test_python_coverage_runs_the_sibling_test(self):
        try:
            import coverage  # noqa: F401
            import pytest  # noqa: F401
        except ImportError:
            self.skipTest("coverage.py or pytest is not installed")
        with tempfile.TemporaryDirectory() as tmp_name:
            root = Path(tmp_name)
            package = root / "pkg"
            package.mkdir()
            (package / "widget.py").write_text(
                "def branch(value):\n"
                "    if value:\n"
                "        return 1\n"
                "    return 0\n",
                encoding="utf-8",
            )
            (package / "test_widget.py").write_text(
                "import sys\n"
                "from pathlib import Path\n"
                "sys.path.insert(0, str(Path(__file__).parent))\n"
                "import widget\n"
                "def test_both():\n"
                "    assert widget.branch(True) == 1\n"
                "    assert widget.branch(False) == 0\n",
                encoding="utf-8",
            )
            covered = gate.run_python_coverage(root, {"pkg/widget.py"}, root / "out" / "coverage.json")
            self.assertGreater(covered["pkg/widget.py"][2].count, 0)
            self.assertGreaterEqual(len(covered["pkg/widget.py"][2].branches), 2)
            self.assertTrue(all(count > 0 for count in covered["pkg/widget.py"][2].branches))

    def test_python_coverage_reports_no_unmeasured_continuation_lines(self):
        try:
            import coverage  # noqa: F401
            import pytest  # noqa: F401
        except ImportError:
            self.skipTest("coverage.py or pytest is not installed")
        source = (
            '"""Multi-line statements, as coverage.py reports them."""\n'
            "def tag(\n"
            "    **labels,\n"
            "):\n"
            "    def wrap(function):\n"
            "        return function\n"
            "    return wrap\n"
            "\n"
            "\n"
            "@tag(\n"
            '    kind="pick",\n'
            ")\n"
            "def pick(\n"
            "    value,\n"
            "    *,\n"
            "    fallback=0,\n"
            ") -> int:\n"
            '    """Doc\n'
            '    string."""\n'
            "    table = {\n"
            '        "one": 1,\n'
            "    }\n"
            "    try:\n"
            "        found = table.get(\n"
            "            value,\n"
            "            fallback,\n"
            "        )\n"
            "    except (\n"
            "        TypeError,\n"
            "    ):\n"
            "        found = fallback\n"
            "    finally:\n"
            "        pass\n"
            "    if (\n"
            "        found\n"
            "        and value\n"
            "    ):\n"
            "        return found\n"
            "    else:\n"
            "        return fallback\n"
        )
        with tempfile.TemporaryDirectory() as tmp_name:
            root = Path(tmp_name)
            package = root / "pkg"
            package.mkdir()
            (package / "multi.py").write_text(source, encoding="utf-8")
            (package / "test_multi.py").write_text(
                "import sys\n"
                "from pathlib import Path\n"
                "sys.path.insert(0, str(Path(__file__).parent))\n"
                "import multi\n"
                "def test_all_paths():\n"
                '    assert multi.pick("one") == 1\n'
                "    assert multi.pick([]) == 0\n",
                encoding="utf-8",
            )
            covered = gate.run_python_coverage(root, {"pkg/multi.py"}, root / "out" / "coverage.json")
            lines = source.splitlines()
            changed = {"pkg/multi.py": set(range(1, len(lines) + 1))}
            report = gate.evaluate(changed, covered, {"pkg/multi.py": lines}, 85)
            self.assertEqual(report.unmeasured, 0, report.missing)
            self.assertEqual(report.line_covered, report.line_total, report.missing)
            self.assertTrue(report.ok, report.missing)

    def test_enforce_python_only_change_and_non_code_change(self):
        try:
            import coverage  # noqa: F401
            import pytest  # noqa: F401
        except ImportError:
            self.skipTest("coverage.py or pytest is not installed")
        old = os.environ.pop("CI_COMMIT_TARGET_BRANCH", None)
        try:
            with tempfile.TemporaryDirectory() as tmp_name:
                root = Path(tmp_name)
                subprocess.run(["git", "init", "-q"], cwd=root, check=True)
                subprocess.run(["git", "config", "user.email", "test@example.com"], cwd=root, check=True)
                subprocess.run(["git", "config", "user.name", "Test"], cwd=root, check=True)
                (root / "README.md").write_text("base\n", encoding="utf-8")
                subprocess.run(["git", "add", "README.md"], cwd=root, check=True)
                subprocess.run(["git", "commit", "-q", "-m", "base"], cwd=root, check=True)
                (root / "README.md").write_text("base\nmore\n", encoding="utf-8")
                subprocess.run(["git", "add", "README.md"], cwd=root, check=True)
                subprocess.run(["git", "commit", "-q", "-m", "docs"], cwd=root, check=True)
                self.assertEqual(gate.enforce(root, root / "build" / "debug", 85, 1), 0)

            with tempfile.TemporaryDirectory() as tmp_name:
                root = Path(tmp_name)
                subprocess.run(["git", "init", "-q"], cwd=root, check=True)
                subprocess.run(["git", "config", "user.email", "test@example.com"], cwd=root, check=True)
                subprocess.run(["git", "config", "user.name", "Test"], cwd=root, check=True)
                package = root / "pkg"
                package.mkdir()
                (package / "widget.py").write_text("def branch(value):\n    return 1\n", encoding="utf-8")
                subprocess.run(["git", "add", "pkg/widget.py"], cwd=root, check=True)
                subprocess.run(["git", "commit", "-q", "-m", "base"], cwd=root, check=True)
                (package / "widget.py").write_text(
                    "def branch(value):\n"
                    "    if value:\n"
                    "        return 1\n"
                    "    return 0\n",
                    encoding="utf-8",
                )
                (package / "test_widget.py").write_text(
                    "import sys\n"
                    "from pathlib import Path\n"
                    "sys.path.insert(0, str(Path(__file__).parent))\n"
                    "import widget\n"
                    "def test_one():\n"
                    "    assert widget.branch(True) == 1\n",
                    encoding="utf-8",
                )
                subprocess.run(["git", "add", "pkg"], cwd=root, check=True)
                subprocess.run(["git", "commit", "-q", "-m", "partial"], cwd=root, check=True)
                self.assertEqual(gate.enforce(root, root / "build" / "debug", 85, 1), 1)
                (package / "test_widget.py").write_text(
                    "import sys\n"
                    "from pathlib import Path\n"
                    "sys.path.insert(0, str(Path(__file__).parent))\n"
                    "import widget\n"
                    "def test_both():\n"
                    "    assert widget.branch(True) == 1\n"
                    "    assert widget.branch(False) == 0\n",
                    encoding="utf-8",
                )
                subprocess.run(["git", "add", "pkg/test_widget.py"], cwd=root, check=True)
                subprocess.run(["git", "commit", "-q", "--amend", "-m", "full"], cwd=root, check=True)
                out = io.StringIO()
                with contextlib.redirect_stdout(out):
                    status = gate.enforce(root, root / "build" / "debug", 85, 1)
                self.assertEqual(status, 0, out.getvalue())
                # The changed test still ran (it covers both branches of
                # widget.py), and is listed instead of scored.
                self.assertIn("  pkg/test_widget.py: 7 lines", out.getvalue())
                self.assertIn("diff-line coverage [tooling]: lines 3/3 (100.0%) branches 2/2", out.getvalue())
        finally:
            if old is not None:
                os.environ["CI_COMMIT_TARGET_BRANCH"] = old

        with tempfile.TemporaryDirectory() as tmp_name:
            root = Path(tmp_name)
            subprocess.run(["git", "init", "-q"], cwd=root, check=True)
            subprocess.run(["git", "config", "user.email", "test@example.com"], cwd=root, check=True)
            subprocess.run(["git", "config", "user.name", "Test"], cwd=root, check=True)
            (root / "src").mkdir()
            (root / "src" / "widget.py").write_text("def branch(value):\n    return 1 if value else 0\n", encoding="utf-8")
            subprocess.run(["git", "add", "src/widget.py"], cwd=root, check=True)
            subprocess.run(["git", "commit", "-q", "-m", "base"], cwd=root, check=True)
            (root / "src" / "widget.py").write_text(
                "def branch(value):\n    if value:\n        return 1\n    return 0\n",
                encoding="utf-8",
            )
            subprocess.run(["git", "add", "src/widget.py"], cwd=root, check=True)
            subprocess.run(["git", "commit", "-q", "-m", "change"], cwd=root, check=True)
            env = dict(os.environ)
            env.pop("CI_COMMIT_TARGET_BRANCH", None)
            old = os.environ.get("CI_COMMIT_TARGET_BRANCH")
            os.environ.pop("CI_COMMIT_TARGET_BRANCH", None)
            try:
                base = gate.detect_git_base(root)
                self.assertEqual(base, "HEAD~1")
                changed = gate.measured_sources(gate.parse_added_lines(gate.git_diff(root, base)))
            finally:
                if old is not None:
                    os.environ["CI_COMMIT_TARGET_BRANCH"] = old
            self.assertIn("src/widget.py", changed)
            with self.assertRaises(RuntimeError):
                gate.git_diff(root, "does-not-exist")
            self.assertEqual(gate._logical_lines("cmd $\nrest"), ["cmd rest"])
            self.assertEqual(gate._logical_lines("tail $"), ["tail "])
            self.assertEqual(gate._expand_ninja("$$HOME", {}), "$HOME")
            self.assertEqual(
                gate.parse_added_lines(
                    "diff --git a/src/App/Widget.cpp b/src/App/Widget.cpp\n"
                    "--- a/src/App/Widget.cpp\n"
                    "+++ src/App/Widget.cpp\n"
                    "@@ -1,0 +1,1 @@\n"
                    "+int added() { return 1; }\n"
                    "\\ No newline at end of file\n"
                ),
                {"src/App/Widget.cpp": {1}},
            )
            self.assertEqual(gate._read_sources(root, {"missing.cpp": {1}}), {})
            os.environ["CI_COMMIT_TARGET_BRANCH"] = "missing-base"
            try:
                self.assertEqual(gate.detect_git_base(root), "HEAD~1")
            finally:
                os.environ.pop("CI_COMMIT_TARGET_BRANCH", None)
                if old is not None:
                    os.environ["CI_COMMIT_TARGET_BRANCH"] = old


def _needs_pytest(case: unittest.TestCase) -> None:
    try:
        import coverage  # noqa: F401
        import pytest  # noqa: F401
    except ImportError:
        case.skipTest("coverage.py or pytest is not installed")


def _git_repo(root: Path) -> None:
    for command in (
        ["git", "init", "-q"],
        ["git", "config", "user.email", "test@example.com"],
        ["git", "config", "user.name", "Test"],
    ):
        subprocess.run(command, cwd=root, check=True)
    # As in FreeCAD's .gitignore: the gate's scratch folder is never committed.
    (root / ".gitignore").write_text("/.ci-diff-coverage/\n", encoding="utf-8")


def _commit(root: Path, message: str) -> None:
    subprocess.run(["git", "add", "-A"], cwd=root, check=True)
    subprocess.run(["git", "commit", "-q", "-m", message], cwd=root, check=True)


_WIDGET_TEST = (
    "import sys\n"
    "from pathlib import Path\n"
    "sys.path.insert(0, str(Path(__file__).parent))\n"
    "import widget\n"
    "def test_both():\n"
    "    assert widget.branch(True) == 1\n"
    "    assert widget.branch(False) == 0\n"
)


class FreeCADPythonCoverageTests(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory()
        self.addCleanup(self.temporary.cleanup)
        self.root = Path(self.temporary.name)
        self.build = self.root / "build/debug"
        self.name = "src/Mod/Draft/pkg/widget.py"
        self.source = self.root / self.name
        self.source.parent.mkdir(parents=True)
        self.source.write_text(
            "import FreeCAD\ndef choose(flag):\n    if flag:\n        return 1\n    return 0\n"
            "def after_exit(flag):\n    if flag:\n        return 42\n    return 0\n",
            encoding="utf-8",
        )
        self.built = self.build / "Mod/Draft/pkg/widget.py"
        self.built.parent.mkdir(parents=True)
        self.built.write_bytes(self.source.read_bytes())
        self.init = self.build / "Mod/Draft/InitGui.py"
        self.init.write_text("FreeCAD.__unit_test__ += ['TestDraftGui', 'TestDraftOtherGui']\n")
        self.program = self.build / "bin/FreeCAD"
        self.program.parent.mkdir()
        self.program.write_text(
            # -E, like FreeCAD's PyConfig, ignores PYTHONPATH while still
            # honoring the user site directory selected through HOME.
            f"#!{sys.executable} -E\n"
            "import os, sys, types\nsys.modules['FreeCAD'] = types.ModuleType('FreeCAD')\n"
            f"sys.path.insert(0, {str(self.build / 'Mod/Draft')!r})\n"
            "from pkg.widget import choose, after_exit\nchoose(sys.argv[-1] == 'TestDraftGui')\n"
            "try: sys.exit(0)\nexcept SystemExit: pass\n"
            "choose(sys.argv[-1] == 'TestDraftGui')\n"
            "after_exit(sys.argv[-1] == 'TestDraftGui')\n"
            "print('Ran 1 test in 0.1s\\n\\nOK')\n",
            encoding="utf-8",
        )
        self.program.chmod(0o755)
        # Model the actual SystemExit -> C exit path, which skips Python
        # atexit callbacks. The startup hook must save before this shortcut.
        with self.program.open("a", encoding="utf-8") as program:
            program.write("sys.stdout.flush()\ntry: sys.exit(0)\nexcept SystemExit as error: os._exit(error.code)\n")

    def test_mesh_app_suite_uses_flat_copy_and_app_registration(self):
        name = "src/Mod/Mesh/App/MeshTestsApp.py"
        source = self.root / name
        source.parent.mkdir(parents=True)
        source.write_text("import FreeCAD\n", encoding="utf-8")
        built = self.build / "Mod/Mesh/MeshTestsApp.py"
        built.parent.mkdir(parents=True)
        built.write_bytes(source.read_bytes())
        init = built.with_name("Init.py")
        init.write_text("FreeCAD.__unit_test__ += ['MeshTestsApp']\n", encoding="utf-8")
        built.with_name("InitGui.py").write_text("FreeCAD.__unit_test__ += ['MeshTestsGui']\n", encoding="utf-8")
        self.assertEqual(gate.freecad_python_targets(self.root, self.build, {name}),
                         ({built.resolve(): name}, ["MeshTestsApp"]))
        nested = self.build / "Mod/Mesh/App/MeshTestsApp.py"
        nested.parent.mkdir()
        nested.write_bytes(source.read_bytes())
        built.write_text("stale\n", encoding="utf-8")
        with self.assertRaisesRegex(RuntimeError, "build copy does not match"):
            gate.freecad_python_targets(self.root, self.build, {name})
        built.write_bytes(source.read_bytes())
        nested.write_text("stale\n", encoding="utf-8")
        self.assertEqual(gate.freecad_python_targets(self.root, self.build, {name}),
                         ({built.resolve(): name}, ["MeshTestsApp"]))
        init.write_text("FreeCAD.__unit_test__ += ['OtherSuite']\n", encoding="utf-8")
        with self.assertRaisesRegex(RuntimeError, "no MeshTestsApp suite registered"):
            gate.freecad_python_targets(self.root, self.build, {name})

    def test_selects_scored_freecad_files_and_content_verified_build_copies(self):
        test = self.root / "src/Mod/Draft/drafttests/test_widget.py"
        test.parent.mkdir()
        test.write_text("import FreeCAD\ndef test_widget(): pass\n")
        plain = self.source.with_name("plain.py")
        plain.write_text("value = 1\n")
        tooling = self.root / "tools/helper.py"
        tooling.parent.mkdir()
        tooling.write_text("import FreeCAD\n")
        names = {self.name, str(test.relative_to(self.root)), str(plain.relative_to(self.root)),
                 str(tooling.relative_to(self.root))}
        copies, suites = gate.freecad_python_targets(self.root, self.build, names)
        self.assertEqual(copies, {self.built.resolve(): self.name})
        self.assertEqual(suites, ["TestDraftGui", "TestDraftOtherGui"])
        self.assertEqual(gate.run_freecad_python_coverage(
            self.root, self.build, {str(plain.relative_to(self.root))}, self.root / "unused/coverage.json"), {})
        self.assertFalse((self.root / "unused").exists())

    def test_injected_workbench_entrypoints_select_embedded_coverage(self):
        expected_copies = {}
        for entrypoint in ("Init.py", "InitGui.py"):
            name = f"src/Mod/Draft/{entrypoint}"
            built = self.init.with_name(entrypoint)
            built.write_text("FreeCAD.__unit_test__ += ['TestDraftGui']\n", encoding="utf-8")
            (self.root / name).write_bytes(built.read_bytes())
            expected_copies[built.resolve()] = name

        self.assertEqual(
            gate.freecad_python_targets(self.root, self.build, set(expected_copies.values())),
            (expected_copies, ["TestDraftGui"]),
        )

    def test_core_bootstrap_uses_registered_suite_and_verified_build_source(self):
        name = "src/App/FreeCADInit.py"
        source = self.root / name
        source.parent.mkdir(parents=True)
        source.write_text("import FreeCAD\n", encoding="utf-8")
        built = self.build / name
        built.parent.mkdir(parents=True)
        built.write_bytes(source.read_bytes())
        init = self.build / "Mod/Test/Init.py"
        init.parent.mkdir(parents=True)
        init.write_text("FreeCAD.__unit_test__ += ['OtherSuite']\n", encoding="utf-8")
        with self.assertRaisesRegex(RuntimeError, "no TestFreeCADInit suite registered"):
            gate.freecad_python_targets(self.root, self.build, {name})

        init.write_text("FreeCAD.__unit_test__ += ['OtherSuite', 'TestFreeCADInit']\n", encoding="utf-8")
        self.assertEqual(
            gate.freecad_python_targets(self.root, self.build, {name}),
            ({built.resolve(): name}, ["TestFreeCADInit"]),
        )
        built.write_text("import FreeCAD\nchanged = True\n", encoding="utf-8")
        with self.assertRaisesRegex(RuntimeError, "build copy does not match"):
            gate.freecad_python_targets(self.root, self.build, {name})

    def make_multiconfig_runtime_fixture(self):
        command = self.build / "bin/FreeCADCmd"
        shutil.copy2(self.program, command)
        library = self.build / "lib/libFreeCADApp.so"
        library.parent.mkdir()
        library.write_text("native library", encoding="utf-8")
        part = self.build / "Mod/Part"
        part.mkdir()
        (part / "Init.py").write_text("# shared module", encoding="utf-8")
        (part / "Part.so").write_text("native extension", encoding="utf-8")
        (part / "notes.somewhere").write_text("shared resource", encoding="utf-8")
        pivy = self.build / "Mod/pivy"
        pivy.mkdir()
        (pivy / "__init__.py").write_text("# bundled package", encoding="utf-8")
        (pivy / "_coin.so").write_text("native extension", encoding="utf-8")
        (self.build / "data").mkdir()
        return command

    def test_marked_runtime_stages_native_outputs_and_shared_resources(self):
        self.make_multiconfig_runtime_fixture()
        stage = self.root / "staged"
        command = gate.stage_multiconfig_runtime(self.build, stage)
        self.assertEqual(command, stage / "Release/bin/FreeCADCmd")
        self.assertTrue(command.is_file())
        self.assertTrue((command.parent / ".freecad-build-tree").is_file())
        self.assertTrue((stage / "Release/lib/libFreeCADApp.so").is_file())
        self.assertTrue((stage / "Release/Mod/Part/Part.so").is_file())
        self.assertFalse((stage / "Mod/Part/Part.so").exists())
        self.assertTrue((stage / "Mod/Part/Init.py").is_file())
        self.assertTrue((stage / "Mod/Part/notes.somewhere").is_file())
        self.assertTrue((stage / "Release/Mod/pivy/__init__.py").is_file())
        self.assertFalse((stage / "Mod/pivy").exists())
        self.assertTrue((stage / "data").is_dir())
        self.assertTrue((self.build / "Mod/Part/Part.so").is_file())
        shutil.rmtree(self.build / "Mod/pivy")
        second = self.root / "copied"
        with mock.patch.object(gate.os, "link", side_effect=OSError("cross-device")):
            gate.stage_multiconfig_runtime(self.build, second)
        self.assertTrue((second / "Release/Mod/Part/Part.so").is_file())
        self.assertFalse((second / "Release/Mod/pivy").exists())

    def test_marked_startup_requires_feature_test_and_sets_expected_config(self):
        self.make_multiconfig_runtime_fixture()
        name = "src/App/FreeCADInit.py"
        source = self.root / name
        source.parent.mkdir(parents=True)
        source.write_text("import FreeCAD\n", encoding="utf-8")
        built = self.build / name
        built.parent.mkdir(parents=True)
        built.write_bytes(source.read_bytes())
        init = self.build / "Mod/Test/Init.py"
        init.parent.mkdir(parents=True)
        init.write_text("FreeCAD.__unit_test__ += ['TestFreeCADInit']\n", encoding="utf-8")
        calls = []

        def fake_suite(tree, suite, gui, env, home, display=None, program=None):
            calls.append((suite, gui, program, env.get("FREECAD_TEST_BUILD_TREE_CONFIG")))
            return 1

        def run_once():
            calls.clear()
            with mock.patch.object(gate, "run_suite", side_effect=fake_suite), \
                    mock.patch.object(
                        gate, "_run", return_value=subprocess.CompletedProcess([], 0, "", ""),
                    ), \
                    mock.patch.object(gate, "load_json_path", return_value={}), \
                    mock.patch.object(gate, "load_freecad_python_coverage", return_value={}):
                gate.run_freecad_python_coverage(
                    self.root, self.build, {name}, self.root / "coverage/marked.json",
                )
            return list(calls)

        with mock.patch.dict(os.environ, {}, clear=False):
            os.environ.pop("FREECAD_TEST_BUILD_TREE_CONFIG", None)
            before = run_once()
            feature = self.root / "tests/multiconfig/test_cmd_imports.py"
            feature.parent.mkdir(parents=True)
            feature.write_text("# feature test file present\n", encoding="utf-8")
            after = run_once()
        self.assertEqual(before, [("TestFreeCADInit", True, None, None)])
        self.assertEqual(len(after), 2)
        self.assertEqual(after[0], ("TestFreeCADInit", True, None, None))
        suite, gui, program, expected_config = after[1]
        self.assertEqual((suite, gui, expected_config), ("TestFreeCADInit", False, "Release"))
        self.assertEqual(program.parts[-3:], ("Release", "bin", "FreeCADCmd"))

    def test_core_bootstrap_coverage_merges_normal_and_marked_startup_branches(self):
        _needs_pytest(self)
        if shutil.which("xvfb-run") is None:
            self.skipTest("xvfb-run is not installed")
        command = self.make_multiconfig_runtime_fixture()
        name = "src/App/FreeCADInit.py"
        source = self.root / name
        source.parent.mkdir(parents=True)
        source.write_text("import FreeCAD\nif marked:\n    result = 1\nelse:\n    result = 0\n", encoding="utf-8")
        built = self.build / name
        built.parent.mkdir(parents=True)
        built.write_bytes(source.read_bytes())
        init = self.build / "Mod/Test/Init.py"
        init.parent.mkdir(parents=True)
        init.write_text("FreeCAD.__unit_test__ += ['TestFreeCADInit']\n", encoding="utf-8")
        feature = self.root / "tests/multiconfig/test_cmd_imports.py"
        feature.parent.mkdir(parents=True)
        feature.write_text("# feature test file present\n", encoding="utf-8")
        runs = self.root / "runs.log"
        self.program.write_text(
            f"#!{sys.executable} -E\n"
            "import os, sys, types\nfrom pathlib import Path\n"
            "sys.modules['FreeCAD'] = types.ModuleType('FreeCAD')\n"
            "marked = (Path(__file__).parent / '.freecad-build-tree').is_file()\n"
            f"with Path({str(runs)!r}).open('a') as log:\n"
            "    log.write(Path(__file__).name + ':' + str(marked) + ':' + str(os.environ.get("
            "'FREECAD_TEST_BUILD_TREE_CONFIG')) + '\\n')\n"
            f"exec(compile(Path({name!r}).read_text(), {name!r}, 'exec'), {{'marked': marked}})\n"
            "print('Ran 1 test in 0.1s\\n\\nOK', flush=True)\n"
            "sys.exit(0)\n",
            encoding="utf-8",
        )
        shutil.copy2(self.program, command)
        with mock.patch.dict(os.environ, {}, clear=False):
            os.environ.pop("FREECAD_TEST_BUILD_TREE_CONFIG", None)
            covered = gate.run_freecad_python_coverage(
                self.root, self.build, {name}, self.root / "coverage/bootstrap.json")
        self.assertEqual(runs.read_text(encoding="utf-8").splitlines(),
                         ["FreeCAD:False:None", "FreeCADCmd:True:Release"])
        self.assertGreater(covered[name][3].count, 0)
        self.assertGreater(covered[name][5].count, 0)
        self.assertEqual(covered[name][2].branches, [1, 1])

    def test_injected_workbench_entrypoint_uses_embedded_coverage(self):
        _needs_pytest(self)
        if shutil.which("xvfb-run") is None:
            self.skipTest("xvfb-run is not installed")
        name = "src/Mod/Draft/InitGui.py"
        source = self.root / name
        source.write_text(
            "class DraftWorkbench(Workbench):\n"
            "    def Activated(self):\n"
            "        return True\n"
            "Gui.addWorkbench(DraftWorkbench())\n"
            "FreeCAD.__unit_test__ += ['TestDraftGui']\n",
            encoding="utf-8",
        )
        self.init.write_bytes(source.read_bytes())
        self.program.write_text(
            f"#!{sys.executable} -E\n"
            "import os, runpy, sys, types\n"
            "app = types.SimpleNamespace(__unit_test__=[])\n"
            "gui = types.SimpleNamespace(addWorkbench=lambda workbench: workbench.Activated())\n"
            f"runpy.run_path({str(self.init)!r}, init_globals={{'Workbench': object, 'Gui': gui, 'FreeCAD': app}})\n"
            "print('Ran 1 test in 0.1s\\n\\nOK', flush=True)\n"
            "sys.exit(0)\n",
            encoding="utf-8",
        )
        self.program.chmod(0o755)
        covered = gate.run_freecad_python_coverage(
            self.root, self.build, {name}, self.root / "coverage/workbench.json")
        self.assertGreater(covered[name][1].count, 0)
        self.assertGreater(covered[name][3].count, 0)
        self.assertGreater(covered[name][4].count, 0)

    def test_missing_suite_or_stale_build_copy_fails_closed(self):
        self.built.write_text("stale build copy\n")
        with self.assertRaisesRegex(RuntimeError, "build copy does not match"):
            gate.freecad_python_targets(self.root, self.build, {self.name})
        self.built.unlink()
        with self.assertRaisesRegex(RuntimeError, "build copy does not match"):
            gate.freecad_python_targets(self.root, self.build, {self.name})
        self.init.unlink()
        with self.assertRaisesRegex(RuntimeError, "no GUI test suite"):
            gate.freecad_python_targets(self.root, self.build, {self.name})
        core = self.root / "src/Gui/widget.py"
        core.parent.mkdir()
        core.write_text("import FreeCAD\n")
        with self.assertRaisesRegex(RuntimeError, "no module GUI suite"):
            gate.freecad_python_targets(self.root, self.build, {"src/Gui/widget.py"})

    def test_loader_requires_branches_and_verified_paths_without_inventing_data(self):
        copies = {self.built.resolve(): self.name}
        for meta in ({}, {"branch_coverage": False}):
            with self.assertRaisesRegex(RuntimeError, "no branch coverage"):
                gate.load_freecad_python_coverage({"meta": meta}, self.root, copies)
        payload = {"meta": {"branch_coverage": True}, "files": {
            str(self.built.relative_to(self.root)): {"executed_lines": [3, 4], "missing_lines": [5],
                                                     "executed_branches": [[3, 4]], "missing_branches": [[3, 5]]},
            "elsewhere/widget.py": {"executed_lines": [99]},
        }}
        loaded = gate.load_freecad_python_coverage(payload, self.root, copies)
        self.assertEqual(set(loaded), {self.name})
        self.assertEqual(loaded[self.name][3].branches, [1, 0])
        missing = gate.load_freecad_python_coverage({"meta": {"branch_coverage": True}}, self.root, copies)
        result = gate.evaluate_gate({self.name: {3, 4, 5}}, missing,
                                    gate._read_sources(self.root, {self.name: {3, 4, 5}}), 85)
        self.assertFalse(result.ok)
        self.assertIn("unmeasured", gate.format_gate(result, 85))
        self.built.write_text("changed during the run\n")
        with self.assertRaisesRegex(RuntimeError, "measured build copy does not match"):
            gate.load_freecad_python_coverage(payload, self.root, copies)

    def test_gui_runs_measure_branches_and_merge_suite_arcs_before_remapping(self):
        _needs_pytest(self)
        if shutil.which("xvfb-run") is None:
            self.skipTest("xvfb-run is not installed")
        output = self.root / "coverage/coverage.json"
        covered = gate.run_freecad_python_coverage(self.root, self.build, {self.name}, output)
        self.assertEqual(set(covered), {self.name})
        self.assertEqual(covered[self.name][3].branches, [1, 1])
        self.assertEqual(covered[self.name][4].count, 1)
        self.assertEqual(covered[self.name][5].count, 1)
        self.assertEqual(covered[self.name][7].count, 1)
        self.assertEqual(covered[self.name][7].branches, [1, 1])
        self.assertTrue(output.is_file())
        # A previous JSON report must never substitute for absent fresh data.
        self.program.write_text(self.program.read_text().replace(" -E\n", " -I\n"))
        with self.assertRaisesRegex(RuntimeError, "command failed"):
            gate.run_freecad_python_coverage(self.root, self.build, {self.name}, output)

    def test_a_suite_that_executes_no_tests_cannot_provide_coverage(self):
        self.program.write_text(self.program.read_text().replace("Ran 1 test", "Ran 0 tests"))
        with mock.patch.object(gate, "run_suite", return_value=0):
            with self.assertRaisesRegex(RuntimeError, "executed zero tests"):
                gate.run_freecad_python_coverage(self.root, self.build, {self.name}, self.root / "coverage/result.json")

    def test_failed_or_incomplete_suite_cannot_supply_coverage_even_with_exit_zero(self):
        for output in ("Ran 1 test in 0.1s\n\nFAILED (failures=1)\n",
                       "Ran 1 test in 0.1s\n", "no test summary",
                       "Ran 1 test in 0.1s\n\nOK\nRan 1 test in 0.1s\n\nFAILED\n"):
            with self.subTest(output=output), mock.patch.object(
                gate, "_run", return_value=subprocess.CompletedProcess([], 0, output, ""),
            ):
                with self.assertRaisesRegex(RuntimeError, "no successful final unittest summary"):
                    gate.run_suite(self.build, "TestDraftGui", True, {}, self.root / "home")

    def test_merged_gui_output_rejects_coin_errors_after_success(self):
        for diagnostic in ("", "Coin error in SoGroup::removeChild(): missing child",
                           "Coin read error: invalid scene"):
            with self.subTest(diagnostic=diagnostic):
                output = f"Ran 1 test in 0.1s\n\nOK\n{diagnostic}\n"
                result = subprocess.CompletedProcess([], 0, output, None)
                with mock.patch.object(gate, "_run", return_value=result) as runner:
                    if diagnostic:
                        with self.assertRaisesRegex(ValueError, "Coin error is never allowed"):
                            gate.run_suite(self.build, "TestDraftGui", True, {}, self.root / "home")
                    else:
                        self.assertEqual(gate.run_suite(
                            self.build, "TestDraftGui", True, {}, self.root / "home"), 1)
                    self.assertTrue(runner.call_args.kwargs["merge_output"])

    def test_suite_summary_preserves_stdout_stderr_order(self):
        for earlier, final, passes in (("OK", "FAILED (failures=1)", False),
                                       ("FAILED (failures=1)", "OK", True)):
            with self.subTest(final=final):
                first = f"Ran 1 test in 0.1s\n\n{earlier}\n".encode()
                last = f"Ran 1 test in 0.1s\n\n{final}\n".encode()
                self.program.write_text(
                    f"#!{sys.executable}\nimport os\n"
                    f"os.write(2, {first!r})\nos.write(1, {last!r})\n",
                )
                if passes:
                    self.assertEqual(gate.run_suite(self.build, "TestDraftGui", True, {}, self.root / "home"), 1)
                else:
                    with self.assertRaisesRegex(RuntimeError, "no successful final unittest summary"):
                        gate.run_suite(self.build, "TestDraftGui", True, {}, self.root / "home")
        self.program.write_text(f"#!{sys.executable}\nprint('failure detail')\nraise SystemExit(3)\n")
        with self.assertRaisesRegex(RuntimeError, r"command failed \(3\)"):
            gate.run_suite(self.build, "TestDraftGui", True, {}, self.root / "home")

    def test_verdict_collects_gui_coverage_even_with_saved_plain_python_data(self):
        changed = {self.name: {3, 4, 5}}
        gui = {self.name: {3: gate.LineCov(1, [1, 1]), 4: gate.LineCov(1), 5: gate.LineCov(1)}}
        saved = self.root / "python.json"
        with mock.patch.object(gate, "detect_git_base", return_value="base"), \
                mock.patch.object(gate, "git_diff", return_value=""), \
                mock.patch.object(gate, "parse_added_lines", return_value=changed), \
                mock.patch.object(gate, "load_python_coverage", return_value=gui), \
                mock.patch.object(gate, "run_python_coverage", side_effect=AssertionError("ran plain pytest")), \
                mock.patch.object(gate, "run_freecad_python_coverage", return_value=gui) as run_gui:
            self.assertEqual(gate.enforce(self.root, self.build, 85, 1, python_json=saved), 0)
            run_gui.assert_called_once()
            # Host coverage cannot waive missing embedded data, or complete
            # an opposite branch slot after the destination IDs were lost.
            run_gui.return_value = {}
            self.assertEqual(gate.enforce(self.root, self.build, 85, 1, python_json=saved), 1)
            run_gui.return_value = {self.name: {3: gate.LineCov(1, [1, 0]),
                                                4: gate.LineCov(1), 5: gate.LineCov(1)}}
            self.assertEqual(gate.enforce(self.root, self.build, 85, 1, python_json=saved), 1)
        with mock.patch.object(gate, "detect_git_base", return_value="base"), \
                mock.patch.object(gate, "git_diff", return_value=""), \
                mock.patch.object(gate, "parse_added_lines", return_value=changed), \
                mock.patch.object(gate, "run_python_coverage", return_value={}), \
                mock.patch.object(gate, "save_python_coverage"), \
                mock.patch.object(gate, "run_freecad_python_coverage", side_effect=AssertionError("GUI before build")):
            self.assertEqual(gate.enforce(self.root, self.build, 85, 1,
                                          python_json=saved, python_only=True), 0)


class FasterPythonCoverageTests(unittest.TestCase):
    def test_subprocess_coverage_survives_a_different_working_directory(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            tools = root / "tools"
            tools.mkdir()
            source = tools / "widget.py"
            source.write_text(
                "def choose(flag):\n    if flag:\n        return 1\n    return 0\n"
                "choose(True)\nchoose(False)\n", encoding="utf-8",
            )
            (tools / "test_widget.py").write_text(
                "import subprocess, sys, tempfile\n"
                "def test_child():\n"
                "    with tempfile.TemporaryDirectory() as elsewhere:\n"
                f"        subprocess.run([sys.executable, {str(source)!r}], cwd=elsewhere, check=True)\n",
                encoding="utf-8",
            )
            coverage = gate.run_python_coverage(root, {"tools/widget.py"}, root / "data/coverage.json", jobs=1)
            self.assertEqual(coverage["tools/widget.py"][3].count, 1)
            self.assertEqual(coverage["tools/widget.py"][4].count, 1)
            self.assertEqual(coverage["tools/widget.py"][2].branches, [1, 1])

    """Parallel pytest files, the test-only path and the hand-off between steps."""

    def test_a_broken_character_in_test_output_does_not_stop_the_run(self):
        _needs_pytest(self)
        with tempfile.TemporaryDirectory() as tmp_name:
            root = Path(tmp_name)
            (root / "test_bytes.py").write_text(
                "import atexit, os\n"
                "atexit.register(os.write, 1, b'\\xe2\\n')\n"
                "def test_ok():\n    assert True\n",
                encoding="utf-8",
            )
            with contextlib.redirect_stdout(io.StringIO()):
                self.assertEqual(gate.run_pytest_files(root, ["test_bytes.py"], [sys.executable], None, 1), 1)

    def test_every_failing_file_is_reported_and_empty_files_are_skipped(self):
        _needs_pytest(self)
        with tempfile.TemporaryDirectory() as tmp_name:
            root = Path(tmp_name)
            (root / "test_good.py").write_text("def test_ok():\n    assert True\n", encoding="utf-8")
            (root / "test_bad_one.py").write_text("def test_no():\n    assert False\n", encoding="utf-8")
            (root / "test_bad_two.py").write_text("def test_no():\n    assert 1 == 2\n", encoding="utf-8")
            (root / "test_empty.py").write_text("VALUE = 1\n", encoding="utf-8")
            out = io.StringIO()
            with contextlib.redirect_stdout(out):
                self.assertEqual(
                    gate.run_pytest_files(root, ["test_good.py", "test_empty.py"], [sys.executable], None, 2), 1,
                )
                with self.assertRaises(RuntimeError) as raised:
                    gate.run_pytest_files(
                        root, ["test_good.py", "test_bad_one.py", "test_bad_two.py"], [sys.executable], None, 3,
                    )
                with self.assertRaisesRegex(RuntimeError, "zero cases"):
                    gate.run_pytest_files(root, ["test_empty.py"], [sys.executable], None, 1)
            message = str(raised.exception)
            self.assertIn("2 file(s)", message)
            self.assertIn("test_bad_one.py (exit 1)", message)
            self.assertIn("test_bad_two.py (exit 1)", message)
            self.assertNotIn("test_good.py (exit", message)
            self.assertIn("python tests: test_empty.py: 0 cases", out.getvalue())

    def test_a_test_only_change_runs_without_coverage(self):
        _needs_pytest(self)
        with tempfile.TemporaryDirectory() as tmp_name:
            root = Path(tmp_name)
            package = root / "pkg"
            package.mkdir()
            (package / "widget.py").write_text(
                "def branch(value):\n    if value:\n        return 1\n    return 0\n", encoding="utf-8",
            )
            (package / "test_widget.py").write_text(_WIDGET_TEST, encoding="utf-8")
            output = root / "out" / "coverage.json"
            out = io.StringIO()
            with contextlib.redirect_stdout(out):
                self.assertEqual(gate.run_python_coverage(root, {"pkg/test_widget.py"}, output, 2), {})
            self.assertIn("only test files changed; 1 file(s) run without coverage", out.getvalue())
            self.assertIn("python tests: pkg/test_widget.py: 1 cases", out.getvalue())
            self.assertFalse(output.parent.exists())
            # pytest 7 reuses its rewritten bytecode when mtime and size match,
            # and the rewrite can land in the same second: change the size and
            # drop the cache so the failing version is the one that runs.
            (package / "test_widget.py").write_text(
                _WIDGET_TEST.replace("== 0", "== 50"), encoding="utf-8",
            )
            shutil.rmtree(package / "__pycache__", ignore_errors=True)
            with contextlib.redirect_stdout(io.StringIO()), self.assertRaisesRegex(RuntimeError, "test_widget.py"):
                gate.run_python_coverage(root, {"pkg/test_widget.py"}, output, 2)

    def test_a_changed_test_pulls_in_only_neighbours_that_name_a_changed_file(self):
        with tempfile.TemporaryDirectory() as tmp_name:
            root = Path(tmp_name)
            tests = root / "tools" / "tests"
            tests.mkdir(parents=True)
            (root / "lib").mkdir()
            (root / "lib" / "widget.py").write_text("VALUE = 1\n", encoding="utf-8")
            (tests / "test_changed.py").write_text("def test_a():\n    assert True\n", encoding="utf-8")
            (tests / "test_other.py").write_text("def test_b():\n    assert True\n", encoding="utf-8")
            (tests / "test_widget_use.py").write_text(
                "import widget\ndef test_c():\n    assert widget.VALUE\n", encoding="utf-8",
            )
            self.assertEqual(
                gate._python_test_files(root, {"tools/tests/test_changed.py"}),
                ["tools/tests/test_changed.py"],
            )
            self.assertEqual(
                gate._python_test_files(root, {"tools/tests/test_changed.py", "lib/widget.py"}),
                ["tools/tests/test_changed.py", "tools/tests/test_widget_use.py"],
            )

    def test_root_entrypoint_selects_its_callers_without_unrelated_or_generated_tests(self):
        with tempfile.TemporaryDirectory() as tmp_name:
            root = Path(tmp_name)
            (root / "build_freecad.py").write_text("VALUE = 1\n", encoding="utf-8")
            for name, reference in (
                ("tests/launcher/test_build.py", "build_freecad"),
                ("tests/other/test_unrelated.py", "unrelated"),
                ("tools/mcp/example/tests/test_protocol.py", "protocol"),
                ("build/debug/tests/test_copy.py", "build_freecad"),
                (".pixi/envs/default/tests/test_dependency.py", "build_freecad"),
                (".venv/tests/test_dependency.py", "build_freecad"),
            ):
                path = root / name
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_text(f"# {reference}\ndef test_value():\n    assert True\n", encoding="utf-8")
            self.assertEqual(
                gate._python_test_files(root, {"build_freecad.py"}),
                ["tests/launcher/test_build.py"],
            )

    def test_the_saved_result_is_used_only_for_the_same_commit_and_diff(self):
        with tempfile.TemporaryDirectory() as tmp_name:
            root = Path(tmp_name)
            _git_repo(root)
            (root / "widget.py").write_text("VALUE = 1\n", encoding="utf-8")
            _commit(root, "base")
            path = root / ".ci-diff-coverage" / "python.json"
            changed = {"widget.py": {1, 3}}
            coverage = {"widget.py": {1: gate.LineCov(2, [1, 0]), 3: gate.LineCov(0, [])}}
            gate.save_python_coverage(path, root, changed, coverage)
            self.assertFalse(path.with_name("python.json.partial").exists())
            out = io.StringIO()
            with contextlib.redirect_stdout(out):
                loaded = gate.load_python_coverage(path, root, changed)
                self.assertEqual(
                    {name: {n: (line.count, line.branches) for n, line in lines.items()}
                     for name, lines in loaded.items()},
                    {"widget.py": {1: (2, [1, 0]), 3: (0, [])}},
                )
                self.assertIsNone(gate.load_python_coverage(path, root, {"widget.py": {1}}))
                (root / "widget.py").write_text("VALUE = 2\n", encoding="utf-8")
                _commit(root, "next")
                self.assertIsNone(gate.load_python_coverage(path, root, changed))
                self.assertIsNone(gate.load_python_coverage(root / "missing.json", root, changed))
                path.write_text("{not json", encoding="utf-8")
                self.assertIsNone(gate.load_python_coverage(path, root, changed))
                path.write_text(json.dumps({"head": "x", "changed": {}, "files": {"a.py": {"1": 3}}}), encoding="utf-8")
                self.assertIsNone(gate.load_python_coverage(path, root, changed))
            text = out.getvalue()
            self.assertIn("python coverage: from", text)
            self.assertIn("was made for another commit or diff; measuring here", text)
            self.assertIn("(FileNotFoundError); measuring here", text)
            self.assertIn("(JSONDecodeError); measuring here", text)
            self.assertIn("(TypeError); measuring here", text)

    def test_the_python_step_hands_its_result_to_the_verdict_step(self):
        _needs_pytest(self)
        old = os.environ.pop("CI_COMMIT_TARGET_BRANCH", None)
        try:
            with tempfile.TemporaryDirectory() as tmp_name:
                root = Path(tmp_name)
                _git_repo(root)
                package = root / "pkg"
                package.mkdir()
                (package / "widget.py").write_text("def branch(value):\n    return 1\n", encoding="utf-8")
                _commit(root, "base")
                (package / "widget.py").write_text(
                    "def branch(value):\n    if value:\n        return 1\n    return 0\n", encoding="utf-8",
                )
                (package / "test_widget.py").write_text(_WIDGET_TEST, encoding="utf-8")
                _commit(root, "change")
                saved = root / ".ci-diff-coverage" / "python.json"
                build = root / "build" / "debug"
                with self.assertRaises(ValueError):
                    gate.enforce(root, build, 85, 1, python_only=True)
                out = io.StringIO()
                with contextlib.redirect_stdout(out):
                    self.assertEqual(gate.enforce(root, build, 85, 2, python_json=saved, python_only=True), 0)
                # The changed test file is measured too, and listed instead of scored.
                self.assertIn("python coverage: 2 changed file(s), 2 measured", out.getvalue())
                self.assertTrue(saved.is_file())
                out = io.StringIO()
                with contextlib.redirect_stdout(out), \
                        mock.patch.object(gate, "run_python_coverage", side_effect=AssertionError("ran again")):
                    self.assertEqual(gate.enforce(root, build, 85, 2, python_json=saved), 0, out.getvalue())
                self.assertIn(f"python coverage: from {saved}", out.getvalue())
                self.assertIn("diff-line coverage [tooling]: lines 3/3 (100.0%) branches 2/2", out.getvalue())
                # A result for another commit is measured again in the verdict step.
                (package / "widget.py").write_text(
                    "def branch(value):\n    if value:\n        return 1\n    return 0\n# note\n",
                    encoding="utf-8",
                )
                _commit(root, "later")
                out = io.StringIO()
                with contextlib.redirect_stdout(out):
                    self.assertEqual(gate.enforce(root, build, 85, 2, python_json=saved), 0, out.getvalue())
                self.assertIn("was made for another commit or diff; measuring here", out.getvalue())
                self.assertIn("python coverage: 1 test file(s), 1 at a time", out.getvalue())
        finally:
            if old is not None:
                os.environ["CI_COMMIT_TARGET_BRANCH"] = old

    def test_the_cli_passes_the_python_flags_to_enforce(self):
        with mock.patch.object(gate, "enforce", return_value=0) as enforce:
            self.assertEqual(
                gate.main(["--enforce", "--python-only", "--python-json", ".ci-diff-coverage/python.json"]), 0,
            )
        kwargs = enforce.call_args.kwargs
        self.assertTrue(kwargs["python_only"])
        self.assertEqual(kwargs["python_json"].parts[-2:], (".ci-diff-coverage", "python.json"))

    def test_side_by_side_gui_suites_get_their_own_display(self):
        calls = []

        def run(command, cwd, env, merge_output=False):
            calls.append(command)
            return subprocess.CompletedProcess(command, 0, "", "Ran 1 test in 0.1s\n\nOK\n")

        with tempfile.TemporaryDirectory() as tmp_name:
            root = Path(tmp_name)
            with mock.patch.object(gate, "_run", side_effect=run):
                gate.run_suite(root, "TestPartGui", True, {}, root / "a", display=100)
                gate.run_suite(root, "TestPartGui", True, {}, root / "b")
                gate.run_suite(root, "TestPartApp", False, {}, root / "c", display=101)
        self.assertEqual(calls[0][:4], ["xvfb-run", "-a", "-n", "100"])
        self.assertNotIn("-n", calls[1][:4])
        self.assertEqual(calls[2][0], "timeout")
        self.assertTrue(calls[2][-3].endswith("FreeCADCmd"))


if __name__ == "__main__":
    unittest.main()

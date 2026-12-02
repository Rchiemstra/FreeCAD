# SPDX-License-Identifier: LGPL-2.1-or-later
"""Positive and negative fixtures for the Valgrind report gate."""

from __future__ import annotations

import importlib.util
from pathlib import Path
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[2]
SCRIPT = ROOT / "ci/woodpecker/check-valgrind-results.py"


def load():
    spec = importlib.util.spec_from_file_location("check_valgrind_results", SCRIPT)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def report(kind: str, tool: str = "memcheck", finished: bool = True, reachable: str = "") -> str:
    errors = ""
    if kind:
        errors += f"<error><kind>{kind}</kind></error>"
    if reachable:
        errors += f"<error><kind>{reachable}</kind></error>"
    state = "FINISHED" if finished else "RUNNING"
    return (
        "<?xml version='1.0'?>"
        "<valgrindoutput>"
        f"<tool>{tool}</tool>"
        f"<status><state>{state}</state></status>"
        f"{errors}"
        "<suppcounts><pair><count>2</count><name>libc.so</name></pair></suppcounts>"
        "</valgrindoutput>"
    )


class ValgrindReportTests(unittest.TestCase):
    def setUp(self):
        self.mod = load()

    def test_memcheck_fails_on_defects_and_reports_reachable_separately(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "App_tests_run.1.xml").write_text(
                report("Leak_DefinitelyLost", reachable="Leak_StillReachable"),
                encoding="utf-8",
            )
            expect = root / "expect.txt"
            expect.write_text("App_tests_run\n", encoding="utf-8")
            self.assertEqual(self.mod.main([
                "inventory", "--tool", "memcheck", "--reports", str(root), "--expect", str(expect),
            ]), 1)
            clean = root / "Base_tests_run.xml"
            clean.write_text(report("", reachable="Leak_StillReachable"), encoding="utf-8")
            expect.write_text("Base_tests_run\n", encoding="utf-8")
            self.assertEqual(self.mod.main([
                "inventory", "--tool", "memcheck", "--reports", str(root), "--expect", str(expect),
            ]), 0)

    def test_missing_empty_and_unfinished_reports_fail(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            expect = root / "expect.txt"
            expect.write_text("Missing_tests_run\n", encoding="utf-8")
            self.assertEqual(self.mod.main([
                "inventory", "--tool", "memcheck", "--reports", str(root), "--expect", str(expect),
            ]), 1)
            empty = root / "Empty_tests_run.xml"
            empty.write_text("   \n", encoding="utf-8")
            expect.write_text("Empty_tests_run\n", encoding="utf-8")
            self.assertEqual(self.mod.main([
                "inventory", "--tool", "memcheck", "--reports", str(root), "--expect", str(expect),
            ]), 1)
            unfinished = root / "Partial_tests_run.xml"
            unfinished.write_text(report("Leak_DefinitelyLost", finished=False), encoding="utf-8")
            expect.write_text("Partial_tests_run\n", encoding="utf-8")
            self.assertEqual(self.mod.main([
                "inventory", "--tool", "memcheck", "--reports", str(root), "--expect", str(expect),
            ]), 1)

    def test_negative_control_must_name_the_defect_and_clean_control_must_be_empty(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            defect = root / "defect.xml"
            defect.write_text(report("Leak_DefinitelyLost"), encoding="utf-8")
            clean = root / "clean.xml"
            clean.write_text(report(""), encoding="utf-8")
            self.assertEqual(self.mod.main(["control", "--xml", str(defect), "--expect-kind", "Leak_DefinitelyLost"]), 0)
            self.assertEqual(self.mod.main(["control", "--xml", str(clean), "--expect-kind", "Leak_DefinitelyLost"]), 1)
            self.assertEqual(self.mod.main(["control", "--xml", str(clean), "--expect-clean"]), 0)
            self.assertEqual(self.mod.main(["control", "--xml", str(defect), "--expect-clean"]), 1)

    def test_helgrind_race_and_lock_order_fail_and_manifest_is_complete(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "App_tests_run.xml").write_text(report("Race", tool="helgrind"), encoding="utf-8")
            expect = root / "expect.txt"
            expect.write_text("App_tests_run\n", encoding="utf-8")
            self.assertEqual(self.mod.main([
                "inventory", "--tool", "helgrind", "--reports", str(root), "--expect", str(expect),
            ]), 1)
            (root / "App_tests_run.xml").write_text(report("LockOrder", tool="helgrind"), encoding="utf-8")
            self.assertEqual(self.mod.main([
                "inventory", "--tool", "helgrind", "--reports", str(root), "--expect", str(expect),
            ]), 1)
            (root / "App_tests_run.xml").write_text(report("", tool="helgrind"), encoding="utf-8")
            self.assertEqual(self.mod.main([
                "inventory", "--tool", "helgrind", "--reports", str(root), "--expect", str(expect),
            ]), 0)
        manifest = ROOT / "ci/woodpecker/valgrind/helgrind-targets.txt"
        self.assertEqual(self.mod.main(["helgrind-targets", "--manifest", str(manifest)]), 0)
        text = manifest.read_text(encoding="utf-8")
        for token in self.mod.REQUIRED_HELGRIND_TOKENS:
            self.assertIn(token, text)

    def test_gtest_results_beside_the_reports_are_not_valgrind_reports(self):
        # Pipeline 1331: run-one writes <name>.gtest.xml next to <name>.<pid>.xml,
        # and a clean Helgrind run failed as "not a Valgrind XML report".
        gtest = "<?xml version='1.0'?><testsuites tests='1' failures='0'/>"
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "App_tests_run.328.xml").write_text(report("", tool="helgrind"), encoding="utf-8")
            (root / "App_tests_run.gtest.xml").write_text(gtest, encoding="utf-8")
            (root / "App_tests_run_extra.7.xml").write_text(report("Race", tool="helgrind"), encoding="utf-8")
            expect = root / "expect.txt"
            expect.write_text("App_tests_run\n", encoding="utf-8")
            self.assertEqual(self.mod.main([
                "inventory", "--tool", "helgrind", "--reports", str(root), "--expect", str(expect),
            ]), 0)
            # The gtest file must not hide a defect in a numbered report either.
            (root / "App_tests_run.329.xml").write_text(report("Race", tool="helgrind"), encoding="utf-8")
            self.assertEqual(self.mod.main([
                "inventory", "--tool", "helgrind", "--reports", str(root), "--expect", str(expect),
            ]), 1)
            names = [path.name for path in self.mod._valgrind_reports(root)]
            self.assertEqual(names, ["App_tests_run.328.xml", "App_tests_run.329.xml", "App_tests_run_extra.7.xml"])
            (root / "App_tests_run.gtest.xml").unlink()
            (root / "App_tests_run.329.xml").unlink()
            (root / "App_tests_run.xml").write_text(report("LockOrder", tool="helgrind"), encoding="utf-8")
            self.assertEqual(self.mod.main([
                "inventory", "--tool", "helgrind", "--reports", str(root), "--expect", str(expect),
            ]), 1)

    def test_summarize_prints_the_first_frames_of_a_finished_report(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            xml = (
                "<?xml version='1.0'?>"
                "<valgrindoutput><tool>memcheck</tool>"
                "<status><state>FINISHED</state></status>"
                "<error><kind>InvalidRead</kind><what>Invalid read of size 4</what>"
                "<stack><frame><fn>Document::recompute</fn><file>Document.cpp</file><line>42</line></frame>"
                "<frame><fn>malloc</fn><obj>/usr/lib/libc.so.6</obj></frame></stack></error>"
                "</valgrindoutput>"
            )
            (root / "App_tests_run.9.xml").write_text(xml, encoding="utf-8")
            from io import StringIO
            import contextlib
            stderr = StringIO()
            with contextlib.redirect_stderr(stderr):
                self.assertEqual(self.mod.main([
                    "summarize", "--reports", str(root), "--name", "App_tests_run", "--limit", "4",
                ]), 0)
            text = stderr.getvalue()
            self.assertIn("InvalidRead", text)
            self.assertIn("Document::recompute Document.cpp:42", text)
            self.assertIn("malloc", text)


if __name__ == "__main__":
    unittest.main()

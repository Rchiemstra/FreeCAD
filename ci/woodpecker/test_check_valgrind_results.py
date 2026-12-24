# SPDX-License-Identifier: LGPL-2.1-or-later
"""Positive and negative fixtures for the Valgrind report gate."""

from __future__ import annotations

import contextlib
import importlib.util
from io import StringIO
from pathlib import Path
import tempfile
import sys
import unittest
from xml.sax.saxutils import escape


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
        f"<args><argv><exe>{escape(sys.executable)}</exe></argv></args>"
        f"<status><state>{state}</state></status>"
        f"{errors}"
        "<suppcounts><pair><count>2</count><name>libc.so</name></pair></suppcounts>"
        "</valgrindoutput>"
    )


def possible(blocks: int, *functions: str, library: str = "/lib/libFreeCADApp.so") -> str:
    frames = "".join(
        f"<frame><obj>{library}</obj>{f'<fn>{escape(name)}</fn>' if name else ''}</frame>"
        for name in functions
    )
    return (
        "<error><kind>Leak_PossiblyLost</kind>"
        f"<xwhat><text>{blocks} blocks</text><leakedblocks>{blocks}</leakedblocks></xwhat>"
        f"<stack>{frames}</stack></error>"
    )


def memcheck(*errors: str) -> str:
    return (
        "<?xml version='1.0'?><valgrindoutput><tool>memcheck</tool>"
        f"<args><argv><exe>{escape(sys.executable)}</exe></argv></args>"
        f"<status><state>FINISHED</state></status>{''.join(errors)}</valgrindoutput>"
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
                "inventory", "--tool", "memcheck", "--build-dir", str(Path(sys.executable).resolve().parent), "--reports", str(root), "--expect", str(expect),
            ]), 1)
            clean = root / "Base_tests_run.xml"
            clean.write_text(report("", reachable="Leak_StillReachable"), encoding="utf-8")
            expect.write_text("Base_tests_run\n", encoding="utf-8")
            self.assertEqual(self.mod.main([
                "inventory", "--tool", "memcheck", "--build-dir", str(Path(sys.executable).resolve().parent), "--reports", str(root), "--expect", str(expect),
            ]), 0)

    def test_missing_empty_and_unfinished_reports_fail(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            expect = root / "expect.txt"
            expect.write_text("Missing_tests_run\n", encoding="utf-8")
            self.assertEqual(self.mod.main([
                "inventory", "--tool", "memcheck", "--build-dir", str(Path(sys.executable).resolve().parent), "--reports", str(root), "--expect", str(expect),
            ]), 1)
            empty = root / "Empty_tests_run.xml"
            empty.write_text("   \n", encoding="utf-8")
            expect.write_text("Empty_tests_run\n", encoding="utf-8")
            self.assertEqual(self.mod.main([
                "inventory", "--tool", "memcheck", "--build-dir", str(Path(sys.executable).resolve().parent), "--reports", str(root), "--expect", str(expect),
            ]), 1)
            unfinished = root / "Partial_tests_run.xml"
            unfinished.write_text(report("Leak_DefinitelyLost", finished=False), encoding="utf-8")
            expect.write_text("Partial_tests_run\n", encoding="utf-8")
            self.assertEqual(self.mod.main([
                "inventory", "--tool", "memcheck", "--build-dir", str(Path(sys.executable).resolve().parent), "--reports", str(root), "--expect", str(expect),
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
                f"<args><argv><exe>{escape(sys.executable)}</exe></argv></args>"
                "<status><state>FINISHED</state></status>"
                "<error><kind>InvalidRead</kind><what>Invalid read of size 4</what>"
                "<stack><frame><fn>Document::recompute</fn><file>Document.cpp</file><line>42</line></frame>"
                "<frame><fn>malloc</fn><obj>/usr/lib/libc.so.6</obj></frame></stack></error>"
                "</valgrindoutput>"
            )
            (root / "App_tests_run.9.xml").write_text(xml, encoding="utf-8")
            stderr = StringIO()
            with contextlib.redirect_stderr(stderr):
                self.assertEqual(self.mod.main([
                    "summarize", "--build-dir", str(Path(sys.executable).parent), "--reports", str(root), "--name", "App_tests_run", "--limit", "4",
                ]), 0)
            text = stderr.getvalue()
            self.assertIn("InvalidRead", text)
            self.assertIn("Document::recompute Document.cpp:42", text)
            self.assertIn("malloc", text)

    def run_main(self, *args: object) -> tuple[int, str, str]:
        out, err = StringIO(), StringIO()
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
            code = self.mod.main([str(arg) for arg in args])
        return code, out.getvalue(), err.getvalue()

    def test_memcheck_inventory_uses_canonical_executable_provenance(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            build, sibling = root / "build", root / "build-extra"
            build.mkdir()
            sibling.mkdir()
            executable, helper = build / "program", sibling / "helper"
            executable.touch()
            helper.touch()
            expect = root / "expect.txt"
            expect.write_text("scenario\n", encoding="utf-8")
            first, second = root / "scenario.1.xml", root / "scenario.2.xml"

            def xml(exe: Path, kind: str = "") -> str:
                return report(kind).replace(escape(sys.executable), escape(str(exe)))

            inventory = ("inventory", "--tool", "memcheck", "--build-dir", build,
                         "--reports", root, "--expect", expect)
            first.write_text(xml(executable), encoding="utf-8")
            second.write_text(xml(helper, "InvalidRead"), encoding="utf-8")
            code, out, _ = self.run_main(*inventory)
            self.assertEqual(code, 0)
            self.assertIn(f"system helper {helper}", out)
            self.assertIn("scenario: memcheck errors=0 reports=1", out)
            baseline = root / "baseline.txt"
            baseline.write_text("", encoding="utf-8")
            first.write_text(memcheck(possible(2, "in_build")).replace(
                escape(sys.executable), escape(str(executable))), encoding="utf-8")
            second.write_text(memcheck(possible(9, "helper_only")).replace(
                escape(sys.executable), escape(str(helper))), encoding="utf-8")
            code, out, _ = self.run_main(*inventory, "--possibly-lost-baseline", baseline)
            self.assertEqual(code, 0)
            self.assertIn("in_build", out)
            self.assertNotIn("helper_only", out)
            second.write_text(xml(executable, "InvalidRead"), encoding="utf-8")
            self.assertEqual(self.run_main(*inventory)[0], 1)
            first.write_text(xml(helper), encoding="utf-8")
            second.write_text(xml(helper), encoding="utf-8")
            self.assertEqual(self.run_main(*inventory)[0], 1)
            first.write_text(xml(executable), encoding="utf-8")
            second.write_text("<valgrindoutput>", encoding="utf-8")
            self.assertEqual(self.run_main(*inventory)[0], 1)
            second.write_text(report("").replace("<args>", "<args><argv><exe>/tmp</exe></argv>"), encoding="utf-8")
            self.assertEqual(self.run_main(*inventory)[0], 1)
            second.write_text(report("").replace("<args>", "<missing>").replace("</args>", "</missing>"), encoding="utf-8")
            self.assertEqual(self.run_main(*inventory)[0], 1)
            second.write_text(xml(helper).replace(str(helper), "relative"), encoding="utf-8")
            self.assertEqual(self.run_main(*inventory)[0], 1)
            second.unlink()
            alias = sibling / "alias"
            alias.symlink_to(executable)
            second.write_text(xml(alias, "InvalidRead"), encoding="utf-8")
            self.assertEqual(self.run_main(*inventory)[0], 1)
            self.assertEqual(self.run_main("inventory", "--tool", "memcheck", "--reports", root,
                                           "--expect", expect)[0], 1)

    def test_summary_and_baseline_ignore_out_of_build_helpers(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            build, sibling = root / "build", root / "build-extra"
            build.mkdir()
            sibling.mkdir()
            executable, helper = build / "program", sibling / "helper"
            executable.touch()
            helper.touch()
            # CI retains reports but deletes the fetched build and its programs.
            executable.unlink()
            build.rmdir()
            helper.unlink()
            sibling.rmdir()

            def write(name, exe, content):
                (root / name).write_text(content.replace(
                    escape(sys.executable), escape(str(exe))), encoding="utf-8")

            write("scenario.1.xml", executable, memcheck(possible(2, "in_build")))
            write("scenario.2.xml", helper, memcheck(possible(9, "in_build"),
                                                      possible(9, "helper_only")))
            output = root / "baseline.txt"
            code, _, _ = self.run_main("possibly-lost", "--build-dir", build,
                                        "--reports", root, "--output", output)
            self.assertEqual(code, 0)
            self.assertIn("scenario\t2\tin_build", output.read_text())
            self.assertNotIn("helper_only", output.read_text())
            write("scenario.1.xml", helper, report("InvalidWrite"))
            write("scenario.2.xml", executable, report("InvalidRead"))
            code, _, err = self.run_main("summarize", "--build-dir", build,
                                         "--reports", root, "--name", "scenario", "--limit", "1")
            self.assertEqual(code, 0)
            self.assertIn("InvalidRead", err)
            self.assertNotIn("InvalidWrite", err)

    def test_possibly_lost_memory_is_compared_with_the_baseline_and_never_fails(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            # Two processes: the larger count is used, not the sum.
            (root / "App_tests_run.1.xml").write_text(memcheck(
                possible(2, "malloc", "known(int)", "main"),
                possible(3, "malloc", "grown(int)", "main"),
                possible(1, "malloc", "shared(int)", "main"),
            ), encoding="utf-8")
            (root / "App_tests_run.2.xml").write_text(memcheck(
                possible(2, "malloc", "known(int)", "main"),
                possible(1, "malloc", "brand_new(int)", "main"),
            ), encoding="utf-8")
            (root / "Base_tests_run.xml").write_text(memcheck(), encoding="utf-8")
            expect = root / "expect.txt"
            expect.write_text("App_tests_run\nBase_tests_run\n", encoding="utf-8")
            baseline = root / "baseline.txt"
            baseline.write_text(
                "# comment\n\n"
                "*\t1\tmalloc < shared < main\n"
                "App_tests_run\t2\tmalloc < known < main\n"
                "App_tests_run\t2\tmalloc < grown < main\n",
                encoding="utf-8",
            )
            inventory = ("inventory", "--tool", "memcheck", "--build-dir", str(Path(sys.executable).resolve().parent), "--reports", root, "--expect", expect)
            code, out, _ = self.run_main(*inventory, "--possibly-lost-baseline", baseline)
            self.assertEqual(code, 0)
            self.assertIn("App_tests_run: entries=4 blocks=7 new=1 increased=1", out)
            self.assertIn("Base_tests_run: entries=0 blocks=0 new=0 increased=0", out)
            self.assertIn("NEW App_tests_run blocks=1 baseline=0: malloc < brand_new < main\n    malloc", out)
            self.assertIn("INCREASED App_tests_run blocks=3 baseline=2: malloc < grown < main", out)
            self.assertIn("2 new or increased entries need a look", out)
            self.assertIn("valgrind memcheck: PASS", out)

            # Without a baseline nothing is compared, and it still does not fail.
            self.assertEqual(self.run_main(*inventory)[0], 0)
            # A definite leak beside it does.
            (root / "Base_tests_run.xml").write_text(report("Leak_DefinitelyLost"), encoding="utf-8")
            self.assertEqual(self.run_main(*inventory, "--possibly-lost-baseline", baseline)[0], 1)

            baseline.write_text("App_tests_run two malloc\n", encoding="utf-8")
            code, _, err = self.run_main(*inventory, "--possibly-lost-baseline", baseline)
            self.assertEqual(code, 1)
            self.assertIn("baseline.txt:1 must be program, blocks, and call chain", err)
            self.assertEqual(self.run_main(*inventory, "--possibly-lost-baseline", root / "none")[0], 1)

    def test_written_baseline_shares_common_entries_and_matches_its_own_reports(self):
        with tempfile.TemporaryDirectory() as tmp:
            first, second = Path(tmp, "first"), Path(tmp, "second")
            first.mkdir()
            second.mkdir()
            names = ["App_tests_run", "Base_tests_run", "Gui_tests_run", "Part_tests_run"]
            for name in names:
                blocks = 9 if name == "Part_tests_run" else 4
                (first / f"{name}.1.xml").write_text(
                    memcheck(possible(blocks, "malloc", "common()", "main")), encoding="utf-8"
                )
            (second / "Gui_tests_run.5.xml").write_text(
                memcheck(possible(6, "malloc", "driver()", "main")), encoding="utf-8"
            )
            (second / "App_tests_run.5.xml").write_text(report("", finished=False), encoding="utf-8")
            (second / "control-defect.xml").write_text(
                memcheck(possible(1, "malloc", "control()")), encoding="utf-8"
            )
            output = Path(tmp, "baseline.txt")
            code, _, err = self.run_main("possibly-lost", "--build-dir", str(Path(sys.executable).parent), "--reports", first, second, "--output", output)
            self.assertEqual(code, 0)
            self.assertIn("skipped:", err)
            text = output.read_text(encoding="utf-8")
            self.assertEqual([line for line in text.splitlines() if not line.startswith("#")], [
                "*\t4\tmalloc < common < main",
                "Gui_tests_run\t6\tmalloc < driver < main",
                "Part_tests_run\t9\tmalloc < common < main",
            ])
            expect = Path(tmp, "expect.txt")
            expect.write_text("\n".join(names), encoding="utf-8")
            _, out, _ = self.run_main(
                "inventory", "--tool", "memcheck", "--build-dir", str(Path(sys.executable).resolve().parent), "--reports", first, "--expect", expect,
                "--possibly-lost-baseline", output,
            )
            self.assertNotIn("POSSIBLY-LOST", out)
            empty = Path(tmp, "empty")
            empty.mkdir()
            self.assertEqual(self.run_main("possibly-lost", "--build-dir", str(Path(sys.executable).parent), "--reports", empty, "--output", output)[0], 1)

    def test_call_chains_name_the_caller_without_templates_and_versions(self):
        def chain(*functions: str, library: str = "/lib/libFreeCADApp.so") -> str:
            root = self.mod.ET.fromstring(memcheck(possible(1, *functions, library=library)))
            return self.mod._signature(root.find("error"))

        self.assertEqual(
            chain(
                "std::__new_allocator<char>::allocate(unsigned long, void const*)",
                "allocate",
                "App::Metadata::Metadata(std::filesystem::path const&)",
                "App::Metadata::Metadata(std::filesystem::path const&)",
                "std::vector<int, std::allocator<int> >::push_back(int&&)",
                "virtual thunk to Gui::View<App::(anonymous namespace)::Key>::show() const",
                "main",
            ),
            "App::Metadata::Metadata < Gui::View::show < main",
        )
        self.assertEqual(chain("a", "b", "c", "d", "e"), "a < b < c < d")
        self.assertEqual(chain("operator new(unsigned long)", "std::string::assign()"),
                         "operator new < std::string::assign")
        self.assertEqual(chain("Base::Less<int>::operator()(int, int) const", "Base::operator<<(int)"),
                         "Base::Less::operator() < Base::operator<<")
        self.assertEqual(chain("void std::_Bind<int>::operator()(int)", "Gui::Key::operator int() const"),
                         "Gui::Key::operator int")
        self.assertEqual(chain("", "", library="/usr/lib/libgallium-25.2.8-0ubuntu0.so"), "[libgallium.so]")
        self.assertEqual(chain("", library="/usr/lib/libpython3.12.so.1.0"), "[libpython3.12.so]")
        self.assertEqual(chain("malloc", library="/usr/libexec/valgrind/vgpreload_memcheck.so"), "(no stack)")

    def test_large_reports_keep_the_count_of_reachable_blocks_but_not_their_stacks(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp, "Gui_tests_run.xml")
            reachable = possible(7, "malloc", "main").replace("Leak_PossiblyLost", "Leak_StillReachable")
            path.write_text(memcheck(reachable, possible(1, "malloc", "main")), encoding="utf-8")
            root = self.mod.parse_report(path)
            self.assertEqual(self.mod.evaluate_memcheck(root), ([], ["Leak_StillReachable"]))
            self.assertEqual([len(error) for error in root.findall("error")], [1, 3])
            code, _, err = self.run_main("summarize", "--build-dir", str(Path(sys.executable).parent), "--reports", tmp)
            self.assertEqual(code, 0)
            self.assertIn("no errors in finished reports", err)
            defect = "<error><kind>InvalidRead</kind><what>Invalid read</what></error>"
            Path(tmp, "control-defect.5.xml").write_text(memcheck(defect), encoding="utf-8")
            _, _, err = self.run_main("summarize", "--build-dir", str(Path(sys.executable).parent), "--reports", tmp)
            self.assertNotIn("control-defect", err)
            _, _, err = self.run_main("summarize", "--build-dir", str(Path(sys.executable).parent), "--reports", tmp, "--name", "control-defect")
            self.assertIn("control-defect.5.xml InvalidRead", err)
            path.write_text("<valgrindoutput><tool>memcheck</tool>", encoding="utf-8")
            with self.assertRaisesRegex(self.mod.ReportError, "unreadable report"):
                self.mod.parse_report(path)


if __name__ == "__main__":
    unittest.main()

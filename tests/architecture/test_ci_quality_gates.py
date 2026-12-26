# SPDX-License-Identifier: LGPL-2.1-or-later
"""Architecture and black-box regression tests for PR quality gates & parallel CI.

Run with:
    python3 -m unittest discover -s tests/architecture -p test_ci_quality_gates.py -v
"""

from __future__ import annotations

import importlib.util
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from xml.sax.saxutils import escape

import yaml

ROOT = Path(__file__).resolve().parents[2]
WOODPECKER = ROOT / ".woodpecker"
CI_SCRIPTS = ROOT / "ci/woodpecker"


def _load_module(name: str, path: Path):
    spec = importlib.util.spec_from_file_location(name, path)
    assert spec is not None and spec.loader is not None
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


class WorkflowQualityGateTests(unittest.TestCase):
    def load_workflow(self, name: str) -> dict:
        return yaml.safe_load((WOODPECKER / name).read_text(encoding="utf-8"))

    def test_memcheck_inventory_retains_build_reports_and_lists_helpers(self):
        checker = CI_SCRIPTS / "check-valgrind-results.py"
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            build = root / "build"
            build.mkdir()
            own, helper = build / "program", root / "helper"
            own.touch()
            helper.touch()
            expect = root / "expect.txt"
            expect.write_text("scenario\n", encoding="utf-8")

            def report(path, exe, error=""):
                path.write_text(
                    f"<valgrindoutput><args><argv><exe>{escape(str(exe))}</exe></argv></args>"
                    f"<status><state>FINISHED</state></status>{error}</valgrindoutput>",
                    encoding="utf-8",
                )

            first, second = root / "scenario.1.xml", root / "scenario.2.xml"
            error = "<error><kind>InvalidRead</kind></error>"
            args = [sys.executable, str(checker), "inventory", "--tool", "memcheck",
                    "--build-dir", str(build), "--reports", str(root), "--expect", str(expect)]
            report(first, own)
            report(second, helper, error)
            result = subprocess.run(args, capture_output=True, text=True, check=False)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertIn("system helper", result.stdout)
            report(second, own, error)
            result = subprocess.run(args, capture_output=True, text=True, check=False)
            self.assertEqual(result.returncode, 1, result.stdout)
            self.assertIn("unsuppressed memcheck error", result.stderr)

    def test_all_quality_workflows_have_matching_pr_triggers_and_exclude_main(self):
        # The heavy workflows run for the same pull requests as ci.yml, but only
        # with the label full-ci ("Heavy checks" in ci.yml).
        ci_when = self.load_workflow("ci.yml")["when"]
        self.assertEqual([entry["event"] for entry in ci_when],
                         [["manual", "tag"], "pull_request", "pull_request_metadata"])
        targets = ci_when[1]["branch"]
        self.assertEqual(ci_when[2]["branch"], targets)
        not_draft = 'CI_COMMIT_PULL_REQUEST_DRAFT != "true"'
        full_ci = '("," + CI_COMMIT_PULL_REQUEST_LABELS + ",") contains ",full-ci,"'
        ready_or_labeled = ('(CI_PIPELINE_EVENT_REASON == "ready_for_review"'
                            ' || CI_PIPELINE_EVENT_REASON == "label_updated")')
        base_when = [
            {"event": ["manual", "tag"]},
            {"event": "pull_request", "branch": targets,
             "evaluate": f"{not_draft} && {full_ci}"},
            {"event": "pull_request_metadata", "branch": targets,
             "evaluate": f"{not_draft} && {ready_or_labeled} && {full_ci}"},
        ]
        # Pull requests run a part of Memcheck, so the complete set is scheduled.
        # The sanitizers run nightly because pull requests run them only before
        # a merge.
        weekly, suites, nightly = "valgrind-weekly", "valgrind-suites", "nightly-sanitizers"
        schedules = {
            "ci-build-address.yml": nightly,
            "ci-build-ubsan.yml": nightly,
            "ci-build-tsan.yml": nightly,
            "ci-asan.yml": nightly,
            "ci-ubsan.yml": nightly,
            "ci-lsan.yml": nightly,
            "ci-tsan.yml": nightly,
            "ci-build-debug.yml": [weekly, suites],
            "ci-valgrind-memcheck.yml": weekly,
            "ci-valgrind-helgrind.yml": weekly,
        }
        self.assertEqual(
            self.load_workflow("ci-valgrind-suites.yml")["when"], [{"event": "cron", "cron": suites}]
        )
        for wf_name, cron in schedules.items():
            with self.subTest(workflow=wf_name):
                wf = self.load_workflow(wf_name)
                self.assertEqual(wf["when"], base_when + [{"event": "cron", "cron": cron}])
                for entry in wf["when"]:
                    self.assertNotIn("main", entry.get("branch", []))

    def test_all_thirteen_quality_gates_are_wired(self):
        ci_steps = {s["name"]: s for s in self.load_workflow("ci.yml")["steps"]}
        asan_steps = {s["name"]: s for s in self.load_workflow("ci-asan.yml")["steps"]}
        ubsan_steps = {s["name"]: s for s in self.load_workflow("ci-ubsan.yml")["steps"]}
        lsan_steps = {s["name"]: s for s in self.load_workflow("ci-lsan.yml")["steps"]}
        tsan_steps = {s["name"]: s for s in self.load_workflow("ci-tsan.yml")["steps"]}
        memcheck_steps = {s["name"]: s for s in self.load_workflow("ci-valgrind-memcheck.yml")["steps"]}
        helgrind_steps = {s["name"]: s for s in self.load_workflow("ci-valgrind-helgrind.yml")["steps"]}
        all_steps = {
            **ci_steps,
            **asan_steps,
            **ubsan_steps,
            **lsan_steps,
            **tsan_steps,
            **memcheck_steps,
            **helgrind_steps,
        }

        required_steps = (
            "freecad-arch-tests",
            "freecad-unit-tests",
            "freecad-integration-tests",
            "freecad-e2e",
            "freecad-mcp-e2e",
            "freecad-mcp-live-gui-1",
            "freecad-mcp-live-gui-2",
            "freecad-clang-production",
            "freecad-sanitizer-probes",
            "freecad-generated-parsers",
            "freecad-asan",
            "freecad-ubsan",
            "freecad-lsan",
            "freecad-tsan-concurrency",
            "freecad-concurrency-stress",
            "freecad-perf-responsiveness",
            "freecad-resource-leaks",
            "freecad-backward-compat",
            "freecad-diff-coverage",
            "freecad-diff-coverage-py",
            "freecad-valgrind-memcheck",
            "freecad-valgrind-helgrind",
        )
        for name in required_steps:
            self.assertIn(name, all_steps, f"missing quality gate step {name}")

    def test_no_step_is_report_only(self):
        # A step with `failure: ignore` lets the pipeline pass when it fails.
        ignored = {
            step["name"]
            for path in sorted(WOODPECKER.glob("*.yml"))
            for step in (self.load_workflow(path.name) or {}).get("steps", [])
            if step.get("failure") == "ignore"
        }
        self.assertEqual(ignored, set(), "quality gates must fail the pipeline")

    def test_ci_dag_has_no_cycles_and_arch_does_not_stall_image_build(self):
        steps = {s["name"]: s for s in self.load_workflow("ci.yml")["steps"]}
        for step in steps.values():
            for dep in step.get("depends_on", []):
                self.assertIn(dep, steps, f"{step['name']} depends on unknown step {dep}")

        def depth(name: str, visiting: set[str] | None = None) -> int:
            visiting = visiting or set()
            self.assertNotIn(name, visiting, f"cycle detected at {name}")
            deps = steps[name].get("depends_on", [])
            if not deps:
                return 0
            return 1 + max(depth(d, visiting | {name}) for d in deps)

        self.assertGreater(
            depth("freecad-arch-tests"),
            depth("ci-images-build-deps"),
            "freecad-arch-tests must not share a Woodpecker level with ci-images-build-deps",
        )
        # Level-8 quality gates must fan out directly from freecad-debug-build.
        for gate in (
            "freecad-concurrency-stress",
            "freecad-perf-responsiveness",
            "freecad-resource-leaks",
            "freecad-backward-compat",
        ):
            self.assertEqual(steps[gate]["depends_on"], ["freecad-debug-build"], gate)
        # The Python half of the coverage gate runs while FreeCAD compiles; the
        # verdict waits for both and stays at the level of the other gates.
        self.assertEqual(steps["freecad-diff-coverage-py"]["depends_on"], ["freecad-configure-debug"])
        self.assertEqual(depth("freecad-diff-coverage-py"), depth("freecad-debug-build"))
        self.assertEqual(
            steps["freecad-diff-coverage"]["depends_on"],
            ["freecad-debug-build", "freecad-diff-coverage-py"],
        )
        self.assertEqual(depth("freecad-diff-coverage"), depth("freecad-unit-tests"))
        # The MCP suites run at the same level as the FreeCAD tests and the
        # coverage gate instead of one level later, behind the slowest of them.
        for name in ("freecad-mcp-core-collab", "freecad-mcp-core-sketch", "freecad-mcp-core-part",
                     "freecad-mcp-core-rest", "freecad-mcp-e2e", "freecad-mcp-load-preflight"):
            self.assertEqual(depth(name), depth("freecad-unit-tests"), name)
        # Live GUI shards must run side-by-side at the same level.
        self.assertEqual(
            steps["freecad-mcp-live-gui-1"]["depends_on"],
            steps["freecad-mcp-live-gui-2"]["depends_on"],
        )

    def test_tests_depend_on_one_build_and_do_not_share_a_docker_volume(self):
        self.assertFalse((WOODPECKER / "ci-sanitizers.yml").exists())
        self.assertFalse((WOODPECKER / "ci-z-tsan.yml").exists())
        pairs = {
            "ci-asan.yml": "ci-build-address",
            "ci-lsan.yml": "ci-build-address",
            "ci-ubsan.yml": "ci-build-ubsan",
            "ci-tsan.yml": "ci-build-tsan",
            "ci-valgrind-memcheck.yml": "ci-build-debug",
            "ci-valgrind-helgrind.yml": "ci-build-debug",
            "ci-valgrind-suites.yml": "ci-build-debug",
        }
        for name, producer in pairs.items():
            workflow = self.load_workflow(name)
            self.assertEqual(workflow["depends_on"], [producer], name)
            step = workflow["steps"][0]
            self.assertEqual(step["depends_on"], [])
            self.assertNotIn("freecad-ci-asan-build", json.dumps(step.get("volumes", [])))
            self.assertEqual(
                step["environment"]["FREECAD_ARTIFACT_ROOT"],
                "/woodpecker/src/github.com/Rchiemstra/FreeCAD/build/ci-artifacts",
            )
            self.assertEqual(step["environment"]["FREECAD_ARTIFACT_URL"], "http://192.168.2.20:8765")
        # Producers move older artifacts to the HDD archive and consumers fetch
        # from it, so both sides need the same path (agent.env mounts it).
        for name in {*pairs, *pairs.values()}:
            name = name if name.endswith(".yml") else name + ".yml"
            step = self.load_workflow(name)["steps"][0]
            self.assertEqual(
                step["environment"]["FREECAD_ARTIFACT_ARCHIVE"], "/woodpecker/artifact-archive", name
            )
        self.assertEqual(self.load_workflow("ci-asan.yml")["steps"][0]["environment"]["SANITIZER_PHASE"], "test")
        self.assertEqual(self.load_workflow("ci-lsan.yml")["steps"][0]["environment"]["SANITIZER_PHASE"], "test")
        self.assertEqual(self.load_workflow("ci-build-address.yml")["steps"][0]["environment"]["SANITIZER_PHASE"], "build")
        self.assertEqual(self.load_workflow("ci-build-address.yml")["steps"][0]["environment"]["SANITIZER_MODE"], "asan")
        self.assertNotIn("depends_on", self.load_workflow("ci-build-address.yml"))
        self.assertNotIn("cmake", (CI_SCRIPTS / "freecad-valgrind.sh").read_text(encoding="utf-8"))

    def test_heavy_builds_and_their_tests_are_pinned_to_the_same_host(self):
        # Artifacts live on the machine that built them, so a consumer on another
        # agent cannot find them. The plain ci workflow must run on any agent.
        hosts = {"ci-build-debug.yml": "b6g9wm3"}
        hosts.update({f"ci-build-{mode}.yml": "b5ywjn3" for mode in ("address", "tsan", "ubsan")})
        for name, host in hosts.items():
            self.assertEqual(self.load_workflow(name)["labels"]["host"], host, name)
        for path in sorted(WOODPECKER.glob("*.yml")):
            workflow = self.load_workflow(path.name)
            if path.name in hosts:
                continue
            producers = [f"{p}.yml" for p in workflow.get("depends_on", []) if f"{p}.yml" in hosts]
            expected = {hosts[p] for p in producers}
            self.assertLessEqual(len(expected), 1, path.name)
            self.assertEqual({workflow["labels"].get("host")} - {None}, expected, path.name)

    def test_test_phase_does_not_compile_and_ubsan_build_uses_its_own_flags(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            stubs = root / "stubs"
            stubs.mkdir()
            cmake_log = root / "cmake.log"
            (stubs / "cmake").write_text(
                "#!/bin/sh\nprintf '%s\\n' \"$*\" >> \"$CMAKE_LOG\"\nexit 99\n",
                encoding="utf-8",
            )
            (stubs / "cmake").chmod(0o755)
            env = os.environ.copy()
            env["PATH"] = f"{stubs}{os.pathsep}{env['PATH']}"
            env["CMAKE_LOG"] = str(cmake_log)
            env["CI_COMMIT_SHA"] = "abc123"
            env["FREECAD_CI_IMAGE"] = "example/image:1"
            env["FREECAD_ARTIFACT_COMPILER"] = "g++ 13.2.0"
            env["FREECAD_ARTIFACT_ROOT"] = str(root / "empty-store")
            env["SANITIZER_PHASE"] = "test"
            env["SANITIZER_MODE"] = "lsan"
            env.pop("FREECAD_ARTIFACT_URL", None)
            env.pop("CCACHE_DIR", None)
            # The script runs in this checkout; never restore or wipe its build tree.
            env.pop("FREECAD_CI_BUILD_CACHE", None)
            tested = subprocess.run(
                ["sh", str(CI_SCRIPTS / "freecad-sanitizer-build-test.sh")],
                cwd=ROOT,
                env=env,
                capture_output=True,
                text=True,
                check=False,
            )
            combined = tested.stdout + tested.stderr
            self.assertNotEqual(tested.returncode, 0)
            self.assertIn("FATAL", combined)
            self.assertFalse(cmake_log.exists(), combined)

            env["SANITIZER_PHASE"] = "build"
            env["SANITIZER_MODE"] = "ubsan"
            built = subprocess.run(
                ["sh", str(CI_SCRIPTS / "freecad-sanitizer-build-test.sh")],
                cwd=ROOT,
                env=env,
                capture_output=True,
                text=True,
                check=False,
            )
            cmake_text = cmake_log.read_text(encoding="utf-8")
            self.assertIn("-DFREECAD_USE_SANITIZER_UBSAN=ON", cmake_text)
            self.assertNotIn("FREECAD_USE_SANITIZER_ASAN", cmake_text)
            self.assertNotEqual(built.returncode, 0)

    def test_tsan_stops_early_when_the_host_memory_layout_is_too_random(self):
        # Base run #1059: 12 of 17 programs stopped before their first test and
        # the log did not name the host setting (#1085).
        def run(bits, setarch_status, mode="tsan"):
            with tempfile.TemporaryDirectory() as tmp:
                root = Path(tmp)
                stubs = root / "stubs"
                stubs.mkdir()
                (stubs / "setarch").write_text(f"#!/bin/sh\nexit {setarch_status}\n", encoding="utf-8")
                (stubs / "setarch").chmod(0o755)
                bits_file = root / "mmap_rnd_bits"
                if bits is not None:
                    bits_file.write_text(f"{bits}\n", encoding="utf-8")
                env = os.environ.copy()
                env["PATH"] = f"{stubs}{os.pathsep}{env['PATH']}"
                env["FREECAD_MMAP_RND_BITS_FILE"] = str(bits_file)
                env["CI_COMMIT_SHA"] = "abc123"
                env["FREECAD_CI_IMAGE"] = "example/image:1"
                env["FREECAD_ARTIFACT_COMPILER"] = "g++ 13.2.0"
                env["FREECAD_ARTIFACT_ROOT"] = str(root / "empty-store")
                env["SANITIZER_PHASE"] = "test"
                env["SANITIZER_MODE"] = mode
                env.pop("FREECAD_ARTIFACT_URL", None)
                env.pop("CCACHE_DIR", None)
                env.pop("FREECAD_CI_BUILD_CACHE", None)
                result = subprocess.run(
                    ["sh", str(CI_SCRIPTS / "freecad-sanitizer-build-test.sh")],
                    cwd=ROOT,
                    env=env,
                    capture_output=True,
                    text=True,
                    check=False,
                )
                # The store is empty, so every run fails; only the reason differs.
                self.assertNotEqual(result.returncode, 0)
                return result.stdout + result.stderr

        fatal = "FATAL: the CI host has vm.mmap_rnd_bits=32"
        stopped = run(32, setarch_status=1)
        self.assertIn(fatal, stopped)
        self.assertIn("sudo sysctl -w vm.mmap_rnd_bits=28", stopped)
        self.assertNotIn("ARTIFACT", stopped)

        for output in (
            run(28, setarch_status=1),
            run(32, setarch_status=0),
            run(32, setarch_status=1, mode="ubsan"),
        ):
            self.assertNotIn("mmap_rnd_bits", output)
            self.assertIn("ARTIFACT", output)

        unknown = run(None, setarch_status=1)
        self.assertIn("WARN: cannot read vm.mmap_rnd_bits", unknown)
        self.assertIn("ARTIFACT", unknown)

    def test_artifact_builds_include_the_freecad_executables(self):
        # build_artifact.py publish requires bin/FreeCAD and bin/FreeCADCmd.
        # Pipeline 1308 built only the test targets and failed after two hours.
        for name in ("freecad-sanitizer-build-test.sh", "freecad-valgrind-debug-build.sh"):
            text = (CI_SCRIPTS / name).read_text(encoding="utf-8")
            builds = [line for line in text.splitlines() if "cmake --build" in line and "--target" in line]
            self.assertTrue(builds, name)
            for line in builds:
                self.assertIn("FreeCADMain ", line + " ", name)
                self.assertIn("FreeCADMainCmd", line, name)

    def test_image_keys_check_covers_all_workflows(self):
        result = subprocess.run(
            ["sh", str(CI_SCRIPTS / "ci-images-key.sh"), "check"],
            cwd=ROOT,
            capture_output=True,
            text=True,
            check=False,
        )
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_sanitizer_suppression_files_exist(self):
        for fname in ("ubsan.supp", "lsan.supp", "tsan.supp"):
            path = CI_SCRIPTS / "sanitizers" / fname
            self.assertTrue(path.is_file(), f"missing suppression file: {path}")

    def test_run_gtest_routes_docking_offscreen_and_preserves_other_environment(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp)
            python = path / "python3"
            python.write_text('#!/bin/sh\nprintf "%s\\n" "$QT_QPA_PLATFORM"\n', encoding="utf-8")
            python.chmod(0o755)
            env = dict(
                os.environ,
                PATH=f"{path}{os.pathsep}{os.environ['PATH']}",
                QT_QPA_PLATFORM="xcb",
            )
            for name, expected in (
                ("ViewDropDocking_tests_run", "offscreen"),
                ("Base_tests_run", "xcb"),
            ):
                with self.subTest(binary=name):
                    binary = path / name
                    binary.touch()
                    result = subprocess.run(
                        [
                            "sh",
                            str(CI_SCRIPTS / "run-gtest.sh"),
                            str(binary),
                            "*",
                            str(path / "result"),
                        ],
                        env=env,
                        capture_output=True,
                        text=True,
                        check=False,
                    )
                    self.assertEqual(result.returncode, 0, result.stderr)
                    self.assertEqual(result.stdout.strip(), expected)

        runner = (CI_SCRIPTS / "run-gtest.sh").read_text(encoding="utf-8")
        self.assertIn("Gui_tests_run|GuiShutdown_tests_run|*Gui*_tests_run)", runner)
        self.assertIn('env QT_QPA_PLATFORM=xcb /usr/bin/xvfb-run', runner)

    def test_run_gtest_runs_zipios_in_a_private_writable_directory(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp)
            python = path / "python3"
            python.write_text('#!/bin/sh\npwd -P\nexit "${FAKE_STATUS:-0}"\n', encoding="utf-8")
            python.chmod(0o755)
            binary = path / "Zipios_tests_run"
            binary.touch()
            source = path / "source"
            source.mkdir()
            source.chmod(0o555)
            env = dict(os.environ, PATH=f"{path}{os.pathsep}{os.environ['PATH']}")
            try:
                for status in ("0", "7"):
                    with self.subTest(status=status):
                        result = subprocess.run(
                            ["sh", str(CI_SCRIPTS / "run-gtest.sh"), str(binary), "*", str(path / "result")],
                            cwd=source,
                            env=dict(env, FAKE_STATUS=status),
                            capture_output=True,
                            text=True,
                            check=False,
                        )
                        self.assertEqual(result.returncode, int(status), result.stderr)
                        work = Path(result.stdout.strip())
                        self.assertNotEqual(work, source.resolve())
                        self.assertFalse(work.exists(), "private directory is removed")
                        self.assertEqual(list(source.iterdir()), [])
            finally:
                source.chmod(0o755)

    def test_docking_fixtures_force_offscreen_before_application_creation(self):
        for name in ("ViewDropDocking.cpp", "OpenGLViewportResize.cpp"):
            with self.subTest(fixture=name):
                source = (ROOT / "tests/src/Gui" / name).read_text(encoding="utf-8")
                self.assertRegex(
                    source,
                    r'static void SetUpTestSuite\(\)\s*\{\s*'
                    r'qputenv\("QT_QPA_PLATFORM",\s*"offscreen"\);',
                )

    def test_every_runner_starts_view_drop_docking_offscreen(self):
        # The fixture models the offscreen backend's two-pixel window frame.
        # Xvfb has no window manager and so no frame: 6 docking tests failed
        # under ASan in pipeline 1331 when the sanitizer runner used Xvfb.
        import re

        for fname in (
            "run-gtest.sh",
            "freecad-sanitizer-build-test.sh",
            "freecad-valgrind.sh",
        ):
            text = (CI_SCRIPTS / fname).read_text(encoding="utf-8")
            self.assertNotRegex(
                text,
                r"\|\s*ViewDropDocking_tests_run\s*\)|ViewDropDocking_tests_run\s*\|",
                f"{fname} groups ViewDropDocking with the Xvfb GUI targets",
            )
            arm = re.search(r"^\s*ViewDropDocking_tests_run\)(.*?);;", text, re.M | re.S)
            self.assertIsNotNone(arm, f"{fname} has no ViewDropDocking launch")
            launches = [arm.group(1)]
            if "dock_launch" in arm.group(1):
                # Resolve every assignment against the gui_launch set before it.
                launches, gui_launch = [], ""
                for line in text.splitlines():
                    match = re.match(r"\s*(gui_launch|dock_launch)=(.*)$", line)
                    if not match:
                        continue
                    value = match.group(2).replace("$gui_launch", gui_launch)
                    if match.group(1) == "gui_launch":
                        gui_launch = value
                    else:
                        launches.append(value)
                self.assertTrue(launches, f"{fname} never sets dock_launch")
            for launch in launches:
                self.assertIn("offscreen", launch, fname)
                self.assertNotIn("xvfb", launch, fname)


class ParallelIntegrationTests(unittest.TestCase):
    def setUp(self):
        self.mod = _load_module("run_integration_parallel", CI_SCRIPTS / "run-integration-parallel.py")

    def test_parse_console_units_fail_closed(self):
        valid = "Banner\nRegistered test units:\n\nModA\nModB\nPlease choose one or use 0 for all\n"
        self.assertEqual(self.mod.parse_console_units(valid), ["ModA", "ModB"])
        with self.assertRaises(ValueError):
            self.mod.parse_console_units("Banner without header\n")
        with self.assertRaises(ValueError):
            self.mod.parse_console_units("Registered test units:\n\nModA\n")
        with self.assertRaises(ValueError):
            self.mod.parse_console_units(
                "Registered test units:\n\nPlease choose one or use 0 for all\n"
            )

    def test_parallel_runner_aggregates_and_fails_closed(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            fake_fc = root / "FreeCADCmd"
            fake_fc.write_text(
                f"#!{sys.executable}\n"
                "import sys\n"
                "if sys.argv[-1] == '-t':\n"
                "    print('Registered test units:\\n\\nModA\\nModB\\nPlease choose one or use 0 for all')\n"
                "elif sys.argv[-1] == 'ModA':\n"
                "    print('test_a (ModA.Case.test_a) ... ok\\nRan 2 tests in 0.100s\\n\\nOK')\n"
                "elif sys.argv[-1] == 'ModB':\n"
                "    print('test_b (ModB.Case.test_b) ... ok\\nRan 3 tests in 0.200s\\n\\nOK (skipped=1)')\n",
                encoding="utf-8",
            )
            fake_fc.chmod(0o755)
            log_path = root / "int.log"
            rc = self.mod.run_parallel_integration(
                str(fake_fc), jobs=2, timeout=60.0, log_path=log_path
            )
            self.assertEqual(rc, 0)
            text = log_path.read_text(encoding="utf-8")
            self.assertIn("Ran 5 tests in", text)
            self.assertIn("OK (skipped=1)", text)

            # Verify check-test-results.py accepts the aggregated parallel log.
            check = subprocess.run(
                [
                    sys.executable,
                    str(CI_SCRIPTS / "check-test-results.py"),
                    "integration",
                    "--exit-code",
                    "0",
                    str(log_path),
                ],
                capture_output=True,
                text=True,
                check=False,
            )
            self.assertEqual(check.returncode, 0, check.stdout + check.stderr)
            self.assertIn("executed=4 skipped=1", check.stdout)


class PerfLeakCompatEvaluatorTests(unittest.TestCase):
    def test_perf_budgets_valid_and_detects_violations(self):
        mod = _load_module("check_perf_responsiveness", CI_SCRIPTS / "check-perf-responsiveness.py")
        budgets = mod.load_budgets(CI_SCRIPTS / "perf-budgets.json")
        self.assertIn("startup_sec", budgets)
        self.assertIn("chain_recompute_sec", budgets)
        ok_metrics = {k: v * 0.5 for k, v in budgets.items()}
        self.assertEqual(mod.evaluate_metrics(ok_metrics, budgets), [])
        bad_metrics = dict(ok_metrics, startup_sec=budgets["startup_sec"] * 2.0)
        violations = mod.evaluate_metrics(bad_metrics, budgets)
        self.assertEqual(len(violations), 1)
        self.assertIn("startup_sec", violations[0])
        missing_violations = mod.evaluate_metrics({}, budgets)
        self.assertEqual(len(missing_violations), len(budgets))

    def test_resource_leak_evaluator_catches_fd_thread_doc_and_rss_leaks(self):
        mod = _load_module("check_resource_leaks", CI_SCRIPTS / "check-resource-leaks.py")
        clean = {
            "ok": True,
            "measured": 10,
            "before": {"fd_count": 4, "threads": 5, "rss_kib": 100000, "open_docs": 0, "scratch_entries": 0},
            "after": {"fd_count": 4, "threads": 5, "rss_kib": 105000, "open_docs": 0, "scratch_entries": 0},
        }
        self.assertEqual(mod.evaluate_leak_report(clean), [])
        leaky = {
            "ok": True,
            "measured": 10,
            "before": {"fd_count": 4, "threads": 5, "rss_kib": 100000, "open_docs": 0, "scratch_entries": 0},
            "after": {"fd_count": 7, "threads": 8, "rss_kib": 150000, "open_docs": 1, "scratch_entries": 2},
        }
        violations = mod.evaluate_leak_report(leaky)
        self.assertEqual(len(violations), 5)

    def test_backward_compat_manifest_fixtures_all_exist(self):
        mod = _load_module("check_backward_compat", CI_SCRIPTS / "check-backward-compat.py")
        fixtures = mod.load_manifest(CI_SCRIPTS / "backward-compat-manifest.json")
        self.assertGreaterEqual(len(fixtures), 10)
        for entry in fixtures:
            path = ROOT / entry["path"]
            self.assertTrue(path.is_file(), f"missing backward-compat fixture: {path}")

    def test_live_gui_shard_partition_is_disjoint_and_complete(self):
        mod = _load_module("freecad_mcp_live_gui_shards", CI_SCRIPTS / "freecad-mcp-live-gui-shards.py")
        mcp_root = ROOT / "tools/mcp/freecad-mcp"
        if not (mcp_root / "tests/live_gui").is_dir():
            self.skipTest("freecad-mcp submodule live_gui tests not present")
        buckets = mod.partition_files(mcp_root, 2)
        self.assertEqual(len(buckets), 2)
        self.assertTrue(all(buckets))
        self.assertEqual(set(buckets[0]) & set(buckets[1]), set())
        all_files = set(mod.discover_live_gui_files(mcp_root))
        self.assertEqual(set(buckets[0]) | set(buckets[1]), all_files)


if __name__ == "__main__":
    unittest.main()

#!/usr/bin/env python3
# SPDX-License-Identifier: LGPL-2.1-or-later

"""Tests for Pixi bootstrapping in the local FreeCAD build wrapper."""

from __future__ import annotations

import contextlib
import importlib.util
import io
import json
import os
import tempfile
import unittest
from pathlib import Path
from unittest import mock


REPO = Path(__file__).resolve().parents[2]
BUILD_SCRIPT = REPO / "build_freecad.py"


def load_build_script():
    spec = importlib.util.spec_from_file_location("build_freecad_under_test", BUILD_SCRIPT)
    module = importlib.util.module_from_spec(spec)
    assert spec.loader is not None
    spec.loader.exec_module(module)
    return module


builder = load_build_script()


class PixiBootstrapTests(unittest.TestCase):
    def test_reads_required_pixi_version_from_manifest(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / "pixi.toml").write_text('[workspace]\nrequires-pixi = ">=0.81.0"\n')
            self.assertEqual(builder.required_pixi_version(root), "0.81.0")

    def test_pixi_on_path_takes_precedence(self):
        with mock.patch.object(builder.shutil, "which", return_value="/tools/pixi"):
            self.assertEqual(builder.command_prefix(True), ["/tools/pixi", "run", "--locked", "--"])

    def test_user_installation_is_found_without_shell_activation(self):
        for platform, name in (("linux", "pixi"), ("win32", "pixi.exe")):
            with self.subTest(platform=platform), tempfile.TemporaryDirectory() as directory:
                root = Path(directory)
                executable = root / ".pixi" / "bin" / name
                executable.parent.mkdir(parents=True)
                executable.touch()
                executable.chmod(0o755)
                with (mock.patch.object(builder.shutil, "which", return_value=None),
                      mock.patch.object(builder.Path, "home", return_value=root),
                      mock.patch.object(builder.sys, "platform", platform),
                      mock.patch.dict(os.environ, {}, clear=True)):
                    self.assertEqual(builder.find_pixi(), str(executable))

    def test_custom_pixi_home_is_supported(self):
        with tempfile.TemporaryDirectory() as directory:
            executable = Path(directory) / "bin" / ("pixi.exe" if builder.sys.platform == "win32" else "pixi")
            executable.parent.mkdir()
            executable.touch()
            executable.chmod(0o755)
            with mock.patch.object(builder.shutil, "which", return_value=None), mock.patch.dict(os.environ, {"PIXI_HOME": directory}):
                self.assertEqual(builder.find_pixi(), str(executable))

    def test_missing_pixi_stops_before_any_system_command(self):
        with (mock.patch.object(builder, "find_pixi", return_value=None),
              mock.patch.object(builder, "run") as run,
              mock.patch.object(builder.sys, "argv", [str(BUILD_SCRIPT)])):
            with self.assertRaisesRegex(SystemExit, "https://pixi.sh.*--no-pixi"):
                builder.main()
            run.assert_not_called()

    def test_native_build_is_an_explicit_opt_in(self):
        with mock.patch.object(builder, "find_pixi") as find:
            self.assertEqual(builder.command_prefix(False), [])
            find.assert_not_called()

    def test_outdated_pixi_is_updated_to_required_version(self):
        calls = []
        originals = (
            builder.required_pixi_version,
            builder.installed_pixi_version,
            builder.run,
        )
        try:
            builder.required_pixi_version = lambda repo: "0.81.0"
            builder.installed_pixi_version = lambda pixi: "0.79.0"
            builder.run = lambda command, **kwargs: calls.append((command, kwargs))

            builder.ensure_compatible_pixi("/usr/bin/pixi", REPO, False)
        finally:
            (
                builder.required_pixi_version,
                builder.installed_pixi_version,
                builder.run,
            ) = originals

        self.assertEqual(
            calls[0][0],
            ["/usr/bin/pixi", "self-update", "--version", "0.81.0"],
        )

    def test_compatible_pixi_is_not_updated(self):
        calls = []
        originals = (
            builder.required_pixi_version,
            builder.installed_pixi_version,
            builder.run,
        )
        try:
            builder.required_pixi_version = lambda repo: "0.81.0"
            builder.installed_pixi_version = lambda pixi: "0.82.1"
            builder.run = lambda *args, **kwargs: calls.append(args)

            builder.ensure_compatible_pixi("/usr/bin/pixi", REPO, False)
        finally:
            (
                builder.required_pixi_version,
                builder.installed_pixi_version,
                builder.run,
            ) = originals

        self.assertEqual(calls, [])

    def test_command_can_retry_once_after_a_transient_failure(self):
        return_codes = iter((1, 0))
        calls = []
        original_run = builder.subprocess.run
        try:
            builder.subprocess.run = lambda command, **kwargs: calls.append(command) or type(
                "Result", (), {"returncode": next(return_codes)}
            )()
            with contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(
                io.StringIO()
            ):
                builder.run(
                    ["pixi", "install"],
                    cwd=REPO,
                    env=None,
                    dry_run=False,
                    retries=1,
                )
        finally:
            builder.subprocess.run = original_run

        self.assertEqual(calls, [["pixi", "install"], ["pixi", "install"]])


class ConfigureTests(unittest.TestCase):
    def test_pixi_build_uses_platform_specific_conda_preset(self):
        expected = f"conda-{builder.host_platform_name()}-release"
        self.assertEqual(builder.configure_preset("release", True), expected)

    def test_system_build_uses_plain_preset_like_ci(self):
        self.assertEqual(builder.configure_preset("debug", False), "debug")

    def test_changed_pixi_lock_invalidates_configure_fingerprint(self):
        import tempfile

        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / "pixi.toml").write_text("[workspace]\n", encoding="utf-8")
            lock = root / "pixi.lock"
            lock.write_text("old\n", encoding="utf-8")
            before = builder.configure_fingerprint(
                root, preset="conda-linux-release", cmake_args=[], use_pixi=True
            )

            lock.write_text("new\n", encoding="utf-8")
            after = builder.configure_fingerprint(
                root, preset="conda-linux-release", cmake_args=[], use_pixi=True
            )

        self.assertNotEqual(before, after)

    def test_preset_and_included_preset_changes_invalidate_configuration(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            preset = root / "CMakePresets.json"
            included = root / "extra.json"
            preset.write_text('{"include": ["extra.json"], "version": 4}')
            included.write_text('{"configurePresets": []}')
            fingerprint = lambda: builder.configure_fingerprint(root, preset="release", cmake_args=[], use_pixi=False)
            before = fingerprint()
            included.write_text('{"configurePresets": [], "version": 4}')
            self.assertNotEqual(before, fingerprint())
            before = fingerprint()
            preset.write_text('{"include": ["extra.json"], "version": 5}')
            self.assertNotEqual(before, fingerprint())

    def test_inheritance_uses_cmake_first_parent_precedence(self):
        preset = builder.resolved_preset(REPO, "conda-linux-release")
        self.assertEqual(preset["generator"], "Ninja")
        self.assertEqual(preset["binaryDir"], "${sourceDir}/build/release")
        self.assertEqual(preset["cacheVariables"]["CMAKE_CXX_COMPILER"]["value"], "clang++")


class BuildWorkflowTests(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory(prefix="freecad build ")
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name)
        (self.root / "CMakePresets.json").write_bytes((REPO / "CMakePresets.json").read_bytes())
        self.build = self.root / "build" / "release"
        self.build.mkdir(parents=True)
        self.cache = self.build / "CMakeCache.txt"
        self.stamp = self.build / ".build_freecad_configure.json"
        self.compatible_cache = {
            "CMAKE_HOME_DIRECTORY": str(self.root.resolve()),
            "BUILD_WITH_CONDA": "ON", "CMAKE_GENERATOR": "Ninja",
        }
        self.write_cache(self.compatible_cache)
        platform = mock.patch.object(builder, "host_platform_name", return_value="linux")
        platform.start()
        self.addCleanup(platform.stop)

    def write_cache(self, values):
        self.cache.write_text("\n".join(f"{key}:STRING={value}" for key, value in values.items()))

    def invoke(self, *arguments, runner=None):
        with (mock.patch.object(builder, "__file__", str(self.root / "build_freecad.py")),
              mock.patch.object(builder.sys, "argv", ["build_freecad.py", "--skip-submodules", *arguments]),
              mock.patch.object(builder, "command_prefix", return_value=["pixi", "run", "--locked", "--"]),
              mock.patch.object(builder, "ensure_compatible_pixi"),
              mock.patch.object(builder, "run", side_effect=runner) as run,
              contextlib.redirect_stdout(io.StringIO())):
            code = builder.main()
            return code, [call.args[0] for call in run.call_args_list]

    def test_compatible_build_stays_incremental(self):
        fingerprint = builder.configure_fingerprint(self.root, preset=f"conda-{builder.host_platform_name()}-release", cmake_args=[], use_pixi=True)
        builder.write_configure_fingerprint(self.stamp, fingerprint)
        code, commands = self.invoke()
        self.assertEqual(code, 0)
        self.assertEqual(commands[0], ["pixi", "install", "--locked"])
        self.assertEqual(commands[1], ["pixi", "run", "--locked", "--", "cmake", "--build", str(self.build), "--config", "Release"])
        self.assertEqual(len(commands), 2)

    def test_incompatible_cache_fails_before_install_or_cmake_even_without_configure(self):
        for option in ([], ["--no-configure"]):
            for overrides, reason in (({"CMAKE_GENERATOR": "Unix Makefiles"}, "generator"),
                                      ({"BUILD_WITH_CONDA": "OFF"}, "backend"),
                                      ({"CMAKE_TOOLCHAIN_FILE": "/old/toolchain.cmake"}, "TOOLCHAIN"),
                                      ({"CMAKE_CXX_COMPILER": "/usr/bin/g++"}, "COMPILER"),
                                      ({"QT_HOST_PATH": "/other/conda"}, "Qt/Pixi"),
                                      ({"Qt6_DIR": "/usr/lib/cmake/Qt6"}, "Qt/Pixi"),
                                      ({"CMAKE_GENERATOR_PLATFORM": "x64"}, "PLATFORM")):
                with self.subTest(option=option, overrides=overrides):
                    self.write_cache({**self.compatible_cache, **overrides})
                    with self.assertRaisesRegex(SystemExit, reason + r"[\s\S]*--fresh"):
                        self.invoke(*option, runner=lambda *a, **k: self.fail("must reject before running commands"))

    def test_fresh_recovers_an_incompatible_cache(self):
        self.write_cache({**self.compatible_cache, "CMAKE_GENERATOR": "Unix Makefiles"})
        code, commands = self.invoke("--fresh")
        self.assertEqual(code, 0)
        self.assertTrue(any("--preset" in command and "--fresh" in command for command in commands))

    def test_explicit_generator_and_toolchain_arguments_are_checked(self):
        self.write_cache({**self.compatible_cache, "CMAKE_TOOLCHAIN_FILE": str(self.root / "custom.cmake")})
        code, commands = self.invoke("--cmake-arg=-GNinja", "--cmake-arg=--toolchain=custom.cmake")
        self.assertEqual(code, 0)
        self.assertTrue(any("--toolchain=custom.cmake" in command for command in commands))
        with self.assertRaisesRegex(SystemExit, "generator"):
            self.invoke("--cmake-arg=-GUnix Makefiles")

    def test_stale_configuration_cannot_be_bypassed_with_no_configure(self):
        with self.assertRaisesRegex(SystemExit, "inputs changed"):
            self.invoke("--no-configure")

    def test_failed_configure_does_not_leave_a_success_stamp(self):
        builder.write_configure_fingerprint(self.stamp, "old")
        def fail_configure(command, **kwargs):
            if "--preset" in command:
                raise SystemExit(9)
        with self.assertRaises(SystemExit):
            self.invoke(runner=fail_configure)
        self.assertFalse(self.stamp.exists())

    def test_full_build_reports_its_own_executable(self):
        executable = builder.build_executable(self.build, "release")
        executable.parent.mkdir(parents=True, exist_ok=True)
        executable.touch()
        result = self.root / "result.json"
        code, _ = self.invoke("--result-file", str(result))
        self.assertEqual(code, 0)
        report = json.loads(result.read_text())
        self.assertEqual(report["executable"], str(executable.resolve()))
        self.assertEqual(report["preset"], f"conda-{builder.host_platform_name()}-release")

    def test_missing_executable_cannot_produce_a_success_result(self):
        result = self.root / "result.json"
        with self.assertRaisesRegex(SystemExit, "executable was not found"):
            self.invoke("--result-file", str(result))
        self.assertFalse(result.exists())


if __name__ == "__main__":
    unittest.main(verbosity=2)

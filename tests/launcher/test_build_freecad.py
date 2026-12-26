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

    def test_native_build_without_cmake_fails_before_running_tools(self):
        with (mock.patch.object(builder.sys, "argv", [str(BUILD_SCRIPT), "--no-pixi"]),
              mock.patch.object(builder.shutil, "which", return_value=None),
              mock.patch.object(builder, "run") as run):
            with self.assertRaisesRegex(SystemExit, "cmake was not found"):
                builder.main()
            run.assert_not_called()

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
    def test_invalid_preset_inheritance_has_an_actionable_error(self):
        for presets in (
            [{"name": "release", "inherits": "missing"}],
            [{"name": "release", "inherits": "parent"}, {"name": "parent", "inherits": "release"}],
        ):
            with self.subTest(presets=presets), tempfile.TemporaryDirectory() as directory:
                root = Path(directory)
                (root / "CMakePresets.json").write_text(json.dumps({"configurePresets": presets}))
                with self.assertRaisesRegex(SystemExit, "Invalid configure preset inheritance"):
                    builder.resolved_preset(root, "release")

    def test_platform_executable_layouts_select_the_requested_configuration(self):
        for platform, relative in (
            ("win32", "bin/Debug/FreeCAD.exe"),
            ("darwin", "bin/FreeCAD.app/Contents/MacOS/FreeCAD"),
        ):
            with self.subTest(platform=platform), tempfile.TemporaryDirectory() as directory:
                root = Path(directory)
                executable = root / relative
                executable.parent.mkdir(parents=True)
                executable.touch()
                with mock.patch.object(builder.sys, "platform", platform):
                    self.assertEqual(builder.build_executable(root, "debug"), executable)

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

    def test_only_reports_existing_executable(self):
        output = io.StringIO()
        with (mock.patch.object(builder, "__file__", str(self.root / "build_freecad.py")),
              mock.patch.object(builder.sys, "argv", ["build_freecad.py", "--skip-submodules", "--no-configure"]),
              mock.patch.object(builder, "command_prefix", return_value=["pixi", "run", "--locked", "--"]),
              mock.patch.object(builder, "ensure_compatible_pixi"),
              mock.patch.object(builder, "run"), contextlib.redirect_stdout(output)):
            self.assertEqual(builder.main(), 0)
            self.assertNotIn("FreeCAD executable:", output.getvalue())
            executable = builder.build_executable(self.build, "release")
            executable.parent.mkdir(parents=True, exist_ok=True)
            executable.touch()
            self.assertEqual(builder.main(), 0)
            self.assertIn(f"FreeCAD executable: {executable}", output.getvalue())

    def test_initial_build_configures_without_an_existing_cache(self):
        self.cache.unlink()
        code, commands = self.invoke()
        self.assertEqual(code, 0)
        self.assertTrue(any("--preset" in command for command in commands))
        self.assertTrue(self.stamp.is_file())

    def test_no_configure_requires_an_existing_cache(self):
        self.cache.unlink()
        with self.assertRaisesRegex(SystemExit, "Run without --no-configure first"):
            self.invoke("--no-configure")

    def test_relative_preset_build_directory_resolves_against_source_root(self):
        path = self.root / "CMakePresets.json"
        settings = json.loads(path.read_text())
        next(preset for preset in settings["configurePresets"] if preset["name"] == "release")["binaryDir"] = "build/release"
        path.write_text(json.dumps(settings))
        code, commands = self.invoke()
        self.assertEqual(code, 0)
        build = next(command for command in commands if "--build" in command)
        self.assertEqual(build[build.index("--build") + 1], str(self.build))

    def test_matching_explicit_compiler_and_toolchain_keep_the_cache_compatible(self):
        toolchain = self.root / "custom.cmake"
        self.write_cache({**self.compatible_cache, "CMAKE_C_COMPILER": "clang",
                          "CMAKE_CXX_COMPILER": "clang++", "CMAKE_TOOLCHAIN_FILE": str(toolchain)})
        code, commands = self.invoke(f"--cmake-arg=-DCMAKE_TOOLCHAIN_FILE:FILEPATH={toolchain}")
        self.assertEqual(code, 0)
        self.assertTrue(any("--preset" in command for command in commands))

    def test_invalid_build_options_do_not_start_tools(self):
        for arguments in (
            ("--fresh", "--no-configure"),
            ("--result-file", "result.json", "--dry-run"),
            ("--result-file", "result.json", "--configure-only"),
            ("--result-file", "result.json", "--target", "FreeCADMain"),
            ("--cmake-arg=-Bother-build",),
        ):
            with self.subTest(arguments=arguments), contextlib.redirect_stderr(io.StringIO()):
                with self.assertRaises(SystemExit) as error:
                    self.invoke(*arguments, runner=lambda *a, **k: self.fail("invalid options started a tool"))
                self.assertEqual(error.exception.code, 2)

    def test_test_and_install_commands_use_the_selected_configuration(self):
        code, commands = self.invoke("--no-configure", "--test", "--install", "--jobs", "2", "--test-filter", "Unit")
        self.assertEqual(code, 0)
        ctest = next(command for command in commands if "ctest" in command)
        install = next(command for command in commands if "--install" in command)
        self.assertEqual(ctest[ctest.index("--build-config") + 1], "Release")
        self.assertEqual(install[install.index("--config") + 1], "Release")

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

    def test_no_configure_uses_a_compatible_cache_without_repeating_configure_options(self):
        for fingerprint in (None, "configured-with-additional-options"):
            with self.subTest(fingerprint=fingerprint):
                if fingerprint is not None:
                    builder.write_configure_fingerprint(self.stamp, fingerprint)
                code, commands = self.invoke("--no-configure")
                self.assertEqual(code, 0)
                self.assertTrue(any("--build" in command for command in commands))
                self.assertFalse(any("--preset" in command for command in commands))

    def test_two_fingerprint_writers_do_not_share_a_temporary_file(self):
        # Writer "a" is held right before its replace; writer "b" then runs to
        # the end. A shared temporary file would already be moved away by "b".
        real_replace = builder.Path.replace
        nested = []
        def replace(path, target):
            if not nested:
                nested.append(True)
                builder.write_configure_fingerprint(self.stamp, "b")
            return real_replace(path, target)
        with mock.patch.object(builder.Path, "replace", replace):
            builder.write_configure_fingerprint(self.stamp, "a")
        self.assertEqual(json.loads(self.stamp.read_text(encoding="utf-8")), {"fingerprint": "a"})
        self.assertEqual(sorted(p.name for p in self.stamp.parent.glob(self.stamp.name + "*")), [self.stamp.name])

    def test_failed_fingerprint_write_removes_its_temporary_file(self):
        with mock.patch.object(builder.Path, "replace", side_effect=OSError("boom")):
            with self.assertRaises(OSError):
                builder.write_configure_fingerprint(self.stamp, "a")
        self.assertEqual(list(self.stamp.parent.glob(self.stamp.name + "*")), [])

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

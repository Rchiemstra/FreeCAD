#!/usr/bin/env python3
# SPDX-License-Identifier: LGPL-2.1-or-later
"""Build result selection and platform environment regressions."""

from __future__ import annotations

import contextlib
import importlib.util
import io
import json
import os
from pathlib import Path
import subprocess
import tempfile
import unittest
from unittest import mock

REPO = Path(__file__).resolve().parents[2]
spec = importlib.util.spec_from_file_location(
    "start_freecad_build_under_test", REPO / "tools/launcher/start_freecad_impl.py"
)
launcher = importlib.util.module_from_spec(spec)
spec.loader.exec_module(launcher)


class BuildSelectionTests(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory(prefix="freecad launcher ")
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name)
        self.release = self.root / "build/release/bin/FreeCAD"
        self.debug = self.root / "build/debug/bin/FreeCAD"
        for path in (self.release, self.debug):
            path.parent.mkdir(parents=True)
            path.touch()
        os.utime(self.release, (1000, 1000))
        os.utime(self.debug, (2000, 2000))
        (self.root / "build_freecad.py").touch()

    def build(self, command):
        self.command = command
        config = command[command.index("--config") + 1]
        result = Path(command[command.index("--result-file") + 1])
        result.write_text(json.dumps({
            "preset": f"conda-linux-{config}",
            "executable": str(self.debug if config == "debug" else self.release),
        }))
        return subprocess.CompletedProcess(command, 0)

    def launch(self, flags, expected):
        with (mock.patch.object(launcher, "_repo_root", return_value=self.root),
              mock.patch.object(launcher.subprocess, "run", side_effect=self.build),
              mock.patch.object(launcher, "_default_freecad", return_value=str(self.debug)) as discover,
              mock.patch.object(launcher, "_port_is_occupied", return_value=False),
              mock.patch.object(launcher, "_ensure_pixi_external_mods"),
              mock.patch.object(launcher, "_ensure_mcp_addon_installed"),
              mock.patch.object(launcher, "_ensure_mcp_auto_start"),
              mock.patch.object(launcher, "_start_freecad", return_value=mock.Mock(spec=subprocess.Popen)) as start,
              mock.patch.object(launcher, "_wait_for_mcp_rpc", return_value="ready") as ready,
              contextlib.redirect_stdout(io.StringIO())):
            self.assertEqual(launcher.main(flags), 0)
            start.assert_called_once_with(expected, [], wait=False)
            ready.assert_called_once()
            self.assertEqual(discover.call_count, 0 if "--build" in flags or "--freecad" in flags else 1)

    def test_release_build_launches_release_despite_newer_debug_and_environment_override(self):
        with mock.patch.dict(os.environ, {"FREECAD": str(self.debug)}):
            self.launch(["--build"], self.release)

    def test_debug_configuration_and_build_options_reach_builder(self):
        self.launch(["--build", "--build-config", "debug", "--build-fresh", "--build-jobs", "2", "--build-skip-submodules"], self.debug)
        self.assertIn("--fresh", self.command)
        self.assertIn("--skip-submodules", self.command)
        self.assertEqual(self.command[self.command.index("--jobs") + 1], "2")

    def test_explicit_freecad_override_wins_after_build(self):
        self.launch(["--build", "--freecad", str(self.debug)], self.debug)

    def test_no_build_keeps_normal_executable_discovery_and_mcp_startup(self):
        self.launch([], self.debug)

    def test_authenticated_modes_receive_the_exact_build_result(self):
        for mode in ("--codex", "--authenticated-isolated"):
            with self.subTest(mode=mode), mock.patch.object(launcher, "_repo_root", return_value=self.root), mock.patch.object(launcher.subprocess, "run", side_effect=self.build), mock.patch.object(launcher, "_start_authenticated_isolated", return_value=0) as start:
                self.assertEqual(launcher.main(["--build", mode]), 0)
                self.assertEqual(start.call_args.args[0].freecad, str(self.release))

    def test_success_without_build_result_is_an_error(self):
        with (mock.patch.object(launcher, "_repo_root", return_value=self.root),
              mock.patch.object(launcher.subprocess, "run", return_value=subprocess.CompletedProcess([], 0)),
              mock.patch.object(launcher, "_default_freecad") as discover,
              mock.patch.object(launcher, "_start_freecad") as start):
            self.assertEqual(launcher.main(["--build"]), 1)
            discover.assert_not_called()
            start.assert_not_called()


class QtPluginTests(unittest.TestCase):
    def test_pixi_launch_uses_locked_environment(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            executable = root / "build/release/bin/FreeCAD"
            with (mock.patch.object(launcher, "_repo_root", return_value=root),
                  mock.patch.object(launcher, "_pixi_for_freecad", return_value="pixi"),
                  mock.patch.object(launcher, "_launch_env", return_value={})):
                command, cwd, _ = launcher._launch_details(executable, ["model.FCStd"])
                self.assertEqual(command, ["pixi", "run", "--locked", "--", "build/release/bin/FreeCAD", "model.FCStd"])
                self.assertEqual(cwd, str(root))

    def test_direct_launch_resolves_relative_executable_before_changing_directory(self):
        executable = Path("build/release/bin/FreeCAD")
        with (mock.patch.object(launcher, "_pixi_for_freecad", return_value=None),
              mock.patch.object(launcher, "_launch_env", return_value={})):
            command, cwd, _ = launcher._launch_details(executable, ["model.FCStd"])
            self.assertEqual(command, [str(executable.resolve()), "model.FCStd"])
            self.assertEqual(cwd, str(executable.resolve().parent))

    def test_external_executable_does_not_inherit_checkout_qt_plugins(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            with (mock.patch.object(launcher, "_repo_root", return_value=root / "checkout"),
                  mock.patch.object(launcher, "_pixi_env_dir", return_value=root / "checkout/.pixi/envs/default")):
                self.assertIsNone(launcher._pixi_env_for_freecad(root / "external/FreeCAD"))

    def test_native_build_is_launched_without_pixi_or_its_qt_plugins(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            environment = root / ".pixi/envs/default"
            (environment / "lib/qt6/plugins/platforms").mkdir(parents=True)
            (root / "pixi.toml").touch()
            build = root / "build/release"
            (build / "bin").mkdir(parents=True)
            executable = build / "bin/FreeCAD"
            executable.touch()
            (build / "CMakeCache.txt").write_text("BUILD_WITH_CONDA:BOOL=OFF\n")
            with (mock.patch.object(launcher, "_repo_root", return_value=root),
                  mock.patch.object(launcher, "_pixi_exe", return_value="pixi"),
                  mock.patch.object(launcher, "_wslg_display_env", return_value={}),
                  mock.patch.object(launcher, "_wslg_graphics_env", return_value={}),
                  mock.patch.dict(os.environ, {}, clear=True)):
                command, _, env = launcher._launch_details(executable, [])
                self.assertEqual(command, [str(executable)])
                self.assertNotIn("QT_PLUGIN_PATH", env)
                self.assertNotIn("CONDA_PREFIX", env)

    def test_platform_layouts_only_export_existing_environment_plugins(self):
        for platform, relative in (("linux", "lib/qt6/plugins"), ("darwin", "plugins"), ("win32", "Library/lib/qt6/plugins")):
            with self.subTest(platform=platform), tempfile.TemporaryDirectory() as directory:
                root = Path(directory)
                plugins = root / relative
                (plugins / "platforms").mkdir(parents=True)
                with mock.patch.object(launcher.sys, "platform", platform):
                    self.assertEqual(launcher._qt_plugin_env(root), {
                        "QT_PLUGIN_PATH": str(plugins),
                        "QT_QPA_PLATFORM_PLUGIN_PATH": str(plugins / "platforms"),
                    })

    def test_missing_plugins_do_not_inject_nonexistent_windows_paths(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / "Library/lib/qt6/plugins/platforms").mkdir(parents=True)
            with mock.patch.object(launcher.sys, "platform", "linux"):
                self.assertEqual(launcher._qt_plugin_env(root), {})

    def test_repo_environment_takes_precedence_over_unrelated_active_conda(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            environment = root / ".pixi/envs/default"
            (environment / "lib/qt6/plugins/platforms").mkdir(parents=True)
            with (mock.patch.object(launcher, "_repo_root", return_value=root),
                  mock.patch.dict(os.environ, {"CONDA_PREFIX": "/unrelated/conda", "QT_PLUGIN_PATH": "/bad/plugins"}),
                  mock.patch.object(launcher, "_wslg_display_env", return_value={}),
                  mock.patch.object(launcher, "_wslg_graphics_env", return_value={})):
                self.assertEqual(launcher._pixi_env_dir(), environment)
                env = launcher._launch_env(root / "build/release/bin/FreeCAD")
                self.assertEqual(env["CONDA_PREFIX"], str(environment))
                self.assertEqual(env["QT_PLUGIN_PATH"], str(environment / "lib/qt6/plugins"))

    def test_launcher_also_finds_pixi_in_user_installation(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            executable = root / ".pixi/bin" / ("pixi.exe" if launcher.sys.platform == "win32" else "pixi")
            executable.parent.mkdir(parents=True)
            executable.touch()
            executable.chmod(0o755)
            with (mock.patch.object(launcher.shutil, "which", return_value=None),
                  mock.patch.object(launcher.Path, "home", return_value=root),
                  mock.patch.dict(os.environ, {}, clear=True)):
                self.assertEqual(launcher._pixi_exe(), str(executable))


class ManagedInstallLinkTests(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory(prefix="freecad launcher links ")
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name)
        self.workbench_name = launcher.PIXI_EXTERNAL_MODS[0]
        self.workbench_install = self.root / "Mod" / self.workbench_name
        self.mcp_install = self.root / "FreeCAD" / "Mod" / launcher.MCP_ADDON_DIRNAME

    def make_source(self, name: str, marker: str) -> Path:
        source = self.root / "sources" / name
        source.mkdir(parents=True)
        (source / marker).write_text(name)
        return source

    def symlink_dir(self, source: Path, target: Path) -> None:
        target.parent.mkdir(parents=True, exist_ok=True)
        try:
            os.symlink(source, target, target_is_directory=True)
        except NotImplementedError as exc:
            self.skipTest(f"directory symlinks are unavailable: {exc}")
        except OSError as exc:
            if os.name == "nt" and getattr(exc, "winerror", None) == 1314:
                self.skipTest(f"Windows symlink privilege is unavailable: {exc}")
            raise

    def test_fresh_workbench_install(self):
        source = self.make_source("current-workbench-source", "current.txt")

        launcher._link_or_copy_dir(source, self.workbench_install)

        self.assertEqual((self.workbench_install / "current.txt").read_text(), "current-workbench-source")

    def test_dangling_workbench_symlink_is_replaced(self):
        old_source = self.root / "sources" / "old-workbench-source"
        old_source.mkdir(parents=True)
        new_source = self.make_source("current-workbench-source", "current.txt")
        self.symlink_dir(old_source, self.workbench_install)
        old_source.rmdir()

        launcher._link_or_copy_dir(new_source, self.workbench_install)

        self.assertTrue(launcher._is_reparse_point(self.workbench_install))
        self.assertEqual(self.workbench_install.resolve(), new_source.resolve())
        self.assertEqual((self.workbench_install / "current.txt").read_text(), "current-workbench-source")

    def test_removing_directory_symlink_preserves_local_source(self):
        source = self.make_source("workbench-source", "keep.txt")
        self.symlink_dir(source, self.workbench_install)

        launcher._remove_install(self.workbench_install)

        self.assertFalse(os.path.lexists(self.workbench_install))
        self.assertEqual((source / "keep.txt").read_text(), "workbench-source")

    def test_stale_mcp_addon_symlink_is_replaced(self):
        old_source = self.make_source("old-mcp-source", "old.txt")
        new_source = self.make_source("current-mcp-source", "new.txt")
        self.symlink_dir(old_source, self.mcp_install)

        launcher._install_mcp_addon_to(self.mcp_install, new_source)

        self.assertTrue(launcher._is_reparse_point(self.mcp_install))
        self.assertEqual(self.mcp_install.resolve(), new_source.resolve())
        self.assertEqual((self.mcp_install / "new.txt").read_text(), "current-mcp-source")
        self.assertTrue((old_source / "old.txt").is_file())

    def test_existing_valid_workbench_symlink_is_retained(self):
        existing_source = self.make_source("existing-workbench-source", "existing.txt")
        new_source = self.make_source("current-workbench-source", "current.txt")
        self.symlink_dir(existing_source, self.workbench_install)

        launcher._link_or_copy_dir(new_source, self.workbench_install)

        self.assertEqual(self.workbench_install.resolve(), existing_source.resolve())
        self.assertEqual((self.workbench_install / "existing.txt").read_text(), "existing-workbench-source")
        self.assertFalse((self.workbench_install / "current.txt").exists())

    def test_existing_valid_workbench_directory_is_retained(self):
        source = self.make_source("current-workbench-source", "current.txt")
        self.workbench_install.mkdir(parents=True)
        (self.workbench_install / "existing.txt").write_text("keep")

        launcher._link_or_copy_dir(source, self.workbench_install)

        self.assertFalse(launcher._is_reparse_point(self.workbench_install))
        self.assertEqual((self.workbench_install / "existing.txt").read_text(), "keep")
        self.assertFalse((self.workbench_install / "current.txt").exists())

    def test_windows_junction_removal_uses_rmdir(self):
        junction = self.root / "Mod" / self.workbench_name
        junction.mkdir(parents=True)
        with (mock.patch.object(launcher.os, "name", "nt"),
              mock.patch.object(launcher.os, "rmdir") as rmdir):
            launcher._remove_link(junction)
        rmdir.assert_called_once_with(junction)


if __name__ == "__main__":
    unittest.main()

#!/usr/bin/env python3
# SPDX-License-Identifier: LGPL-2.1-or-later
"""Exercise the wrapper and real CMake in a tiny disposable source tree."""

from __future__ import annotations

import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest

REPO = Path(__file__).resolve().parents[2]


@unittest.skipIf(sys.platform == "win32", "uses a Unix executable shim")
class BuildProcessTests(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory(prefix="freecad process ")
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name)
        self.script = self.root / "build_freecad.py"
        shutil.copyfile(REPO / "build_freecad.py", self.script)
        self.environment = os.environ.copy()
        self.environment["PIXI_HOME"] = str(self.root / "missing-pixi")
        # Hide the user's Pixi executable without changing their home/profile.
        self.environment["PATH"] = os.pathsep.join(
            part for part in self.environment.get("PATH", "").split(os.pathsep)
            if not any((Path(part) / name).is_file() for name in ("pixi", "pixi.exe"))
        )
        platform = "macos" if sys.platform == "darwin" else "linux"
        presets = {"version": 3, "configurePresets": [
            {"name": "release", "binaryDir": "${sourceDir}/build/release", "generator": "Ninja Multi-Config"},
            {"name": f"conda-{platform}-release", "inherits": "release", "generator": "Ninja",
             "cacheVariables": {"BUILD_WITH_CONDA": "ON"}},
        ]}
        (self.root / "CMakePresets.json").write_text(json.dumps(presets))
        (self.root / "CMakeLists.txt").write_text(
            'cmake_minimum_required(VERSION 3.21)\nproject(LauncherProbe NONE)\n'
            'file(MAKE_DIRECTORY "${CMAKE_BINARY_DIR}/bin")\n'
            'file(WRITE "${CMAKE_BINARY_DIR}/bin/FreeCAD" "probe")\n'
        )

    def run_builder(self, *arguments):
        return subprocess.run(
            [sys.executable, str(self.script), "--skip-submodules", *arguments],
            cwd=self.root, env=self.environment, capture_output=True, text=True, timeout=30,
        )

    def test_missing_pixi_never_invokes_available_system_cmake(self):
        tools = self.root / "tools"
        tools.mkdir()
        marker = self.root / "system-cmake-was-run"
        cmake = tools / "cmake"
        cmake.write_text(f"#!{sys.executable}\nfrom pathlib import Path\nPath({str(marker)!r}).touch()\n")
        cmake.chmod(0o755)
        self.environment["PATH"] = str(tools)
        result = self.run_builder()
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("Install Pixi", result.stderr)
        self.assertFalse(marker.exists())

    @unittest.skipUnless(shutil.which("cmake") and shutil.which("ninja"), "requires CMake and Ninja")
    def test_separate_native_configure_and_build_keeps_configure_options(self):
        # CI's plain Debug preset has no generator; the configure step selects
        # Ninja explicitly, while the subsequent build only says --no-configure.
        preset_file = self.root / "CMakePresets.json"
        presets = json.loads(preset_file.read_text())
        del presets["configurePresets"][0]["generator"]
        preset_file.write_text(json.dumps(presets))
        configured = self.run_builder(
            "--no-pixi", "--configure-only", "--cmake-arg=-GNinja",
            "--cmake-arg=-DLAUNCHER_CI_OPTION=kept",
        )
        self.assertEqual(configured.returncode, 0, configured.stdout + configured.stderr)
        built = self.run_builder("--no-pixi", "--no-configure")
        self.assertEqual(built.returncode, 0, built.stdout + built.stderr)
        self.assertNotIn("--preset", built.stdout)
        cache = (self.root / "build/release/CMakeCache.txt").read_text()
        self.assertIn("LAUNCHER_CI_OPTION:UNINITIALIZED=kept", cache)

    @unittest.skipUnless(shutil.which("cmake") and shutil.which("ninja"), "requires CMake and Ninja")
    def test_native_cache_is_rejected_then_fresh_configure_recovers_and_stays_incremental(self):
        report = self.root / "result.json"
        native = self.run_builder("--no-pixi", "--result-file", str(report))
        self.assertEqual(native.returncode, 0, native.stdout + native.stderr)
        self.assertEqual(json.loads(report.read_text())["preset"], "release")

        # A stand-in only supplies Pixi's command dispatch. CMake configuration,
        # cache replacement, build and result reporting all run as subprocesses.
        tools = self.root / "tools"
        tools.mkdir()
        pixi = tools / "pixi"
        pixi.write_text(
            f"#!{sys.executable}\nimport subprocess, sys\n"
            "args = sys.argv[1:]\n"
            "if args[0] == '--version': print('pixi 99.0.0')\n"
            "elif args[0] == 'install': print('probe environment installed')\n"
            "elif args[0] == 'run': raise SystemExit(subprocess.call(args[args.index('--') + 1:]))\n"
            "else: raise SystemExit(19)\n"
        )
        pixi.chmod(0o755)
        self.environment["PATH"] = str(tools) + os.pathsep + self.environment["PATH"]
        incompatible = self.run_builder()
        self.assertNotEqual(incompatible.returncode, 0)
        self.assertIn("Incompatible CMake cache", incompatible.stderr)
        self.assertIn("--fresh", incompatible.stderr)
        self.assertNotIn("probe environment installed", incompatible.stdout)

        recovered = self.run_builder("--fresh", "--result-file", str(report))
        self.assertEqual(recovered.returncode, 0, recovered.stdout + recovered.stderr)
        result = json.loads(report.read_text())
        self.assertTrue(result["preset"].startswith("conda-"))
        self.assertEqual(result["executable"], str(self.root / "build/release/bin/FreeCAD"))
        incremental = self.run_builder()
        self.assertEqual(incremental.returncode, 0, incremental.stdout + incremental.stderr)
        self.assertIn("no work to do", incremental.stdout)
        self.assertNotIn("--preset", incremental.stdout)


if __name__ == "__main__":
    unittest.main()

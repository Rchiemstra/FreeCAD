#!/usr/bin/env python3
# SPDX-License-Identifier: LGPL-2.1-or-later
"""Verify bundled Pivy aborts CMake configuration when install_helpers.py fails."""

import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
DEFAULT_PIVY_CMAKE = ROOT / "src/3rdParty/pivy/CMakeLists.txt"

WRAPPER_CMAKELISTS = """\
cmake_minimum_required(VERSION 3.18)
project(PivyHeaderGeneratorCheck LANGUAGES NONE)
list(PREPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cmake_modules")
add_library(Coin INTERFACE)
set(Coin_SOURCE_DIR "${TEST_COIN_SOURCE_DIR}")
set(Coin_BINARY_DIR "${CMAKE_BINARY_DIR}/coin")
set(COIN_VERSION "4.0.0")
set(PIVY_USE_SOQT OFF CACHE BOOL "" FORCE)
set(PIVY_GENERATE_PYI OFF CACHE BOOL "" FORCE)
add_subdirectory("${TEST_PIVY_SOURCE_DIR}" pivy)
"""

FIND_SWIG_CMAKE = """\
set(SWIG_FOUND TRUE)
set(SWIG_VERSION "4.0.0")
set(SWIG_USE_FILE "${CMAKE_CURRENT_LIST_DIR}/UseSWIG.cmake")
"""

FIND_PYTHON_CMAKE = """\
set(Python_FOUND TRUE)
set(Python_Interpreter_FOUND TRUE)
set(Python_Development_FOUND TRUE)
set(Python_EXECUTABLE "${TEST_PYTHON_EXECUTABLE}")
set(Python_SITEARCH "${CMAKE_BINARY_DIR}/sitearch")
"""


class PivyGeneratorFailureTests(unittest.TestCase):
    pivy_cmake = DEFAULT_PIVY_CMAKE
    cmake_executable = None

    def setUp(self):
        self.cmake = (
            self.cmake_executable
            or os.environ.get("CMAKE_COMMAND")
            or shutil.which("cmake")
        )
        self.assertTrue(self.cmake, "cmake is required")
        self.pivy_dir = Path(self.pivy_cmake).resolve().parent
        self.assertTrue(
            (self.pivy_dir / "CMakeLists.txt").is_file(),
            f"bundled Pivy submodule is not initialized at {self.pivy_dir}",
        )
        self.tmp = tempfile.TemporaryDirectory(prefix="pivy-generator-")
        self.addCleanup(self.tmp.cleanup)
        self.root = Path(self.tmp.name)

    def _configure(self, name, *, header_text, python_exe=sys.executable):
        case = self.root / name
        pivy_src = case / "pivy source"
        coin_src = case / "coin source"
        wrapper = case / "wrapper"
        modules = wrapper / "cmake_modules"
        build = case / "build"

        (pivy_src / "pivy").mkdir(parents=True)
        (pivy_src / "interfaces").mkdir()
        (pivy_src / "Inventor").mkdir()
        (coin_src / "include/Inventor").mkdir(parents=True)
        modules.mkdir(parents=True)

        for rel in (
            "CMakeLists.txt",
            "install_helpers.py",
            "TargetCopyFiles.cmake",
            "pivy/pivy_meta.py",
        ):
            shutil.copy2(self.pivy_dir / rel, pivy_src / rel)
        (pivy_src / "interfaces/CMakeLists.txt").write_text("", encoding="utf-8")
        (pivy_src / "Inventor/SbImage.i").write_text(
            "// minimal interface stub\n", encoding="utf-8"
        )
        (coin_src / "include/Inventor/SbImage.h").write_text(
            header_text, encoding="utf-8"
        )

        (modules / "FindSWIG.cmake").write_text(FIND_SWIG_CMAKE, encoding="utf-8")
        (modules / "UseSWIG.cmake").write_text("", encoding="utf-8")
        (modules / "FindPython.cmake").write_text(FIND_PYTHON_CMAKE, encoding="utf-8")
        (wrapper / "CMakeLists.txt").write_text(WRAPPER_CMAKELISTS, encoding="utf-8")

        result = subprocess.run(
            [
                self.cmake,
                "-S", str(wrapper),
                "-B", str(build),
                f"-DTEST_PIVY_SOURCE_DIR={pivy_src.as_posix()}",
                f"-DTEST_COIN_SOURCE_DIR={coin_src.as_posix()}",
                f"-DTEST_PYTHON_EXECUTABLE={Path(python_exe).as_posix()}",
            ],
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            text=True,
            timeout=60,
        )
        return result, pivy_src

    def test_failing_install_helpers_aborts_configure(self):
        # Real install_helpers.py exits 1 when a matched Coin header is empty.
        result, _ = self._configure("failing_generator", header_text="")
        self.assertNotEqual(result.returncode, 0, result.stdout)
        self.assertIn("install_helpers.py failed: 1", result.stdout)

    def test_unavailable_interpreter_aborts_configure(self):
        missing = self.root / "missing python" / "python3"
        result, _ = self._configure(
            "missing_python",
            header_text="#include <Inventor/SbBasic.h>\n",
            python_exe=missing,
        )
        self.assertNotEqual(result.returncode, 0, result.stdout)
        self.assertIn("install_helpers.py failed:", result.stdout)

    def test_valid_header_generation_succeeds(self):
        result, pivy_src = self._configure(
            "valid_header",
            header_text="#include <Inventor/SbBasic.h>\n",
        )
        self.assertEqual(result.returncode, 0, result.stdout)
        generated = (pivy_src / "Inventor/SbImage.h").read_text(encoding="utf-8")
        self.assertIn("#ifdef __PIVY__", generated)
        self.assertIn("%include Inventor/SbImage.i", generated)
        self.assertIn("#include <Inventor/SbBasic.h>", generated)


if __name__ == "__main__":
    if len(sys.argv) == 3 and not sys.argv[1].startswith("-"):
        PivyGeneratorFailureTests.pivy_cmake = Path(sys.argv[1])
        PivyGeneratorFailureTests.cmake_executable = sys.argv[2]
        unittest.main(argv=[sys.argv[0]])
    else:
        unittest.main()

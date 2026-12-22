#!/usr/bin/env python3
# SPDX-License-Identifier: LGPL-2.1-or-later
"""Verify Linux Conda C++ runtime link-path setup through real CMake/Ninja.

Runs FreeCAD's actual CompilerChecksAndSetups() and
SetGlobalCompilerAndLinkerSettings() macros in a tiny fixture, including a fake
Qt6Core that requires the newer CXXABI_1.3.15 runtime symbol.
"""

import os
from pathlib import Path
import shlex
import shutil
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]

FIXTURE = """\
cmake_minimum_required(VERSION 3.22.0)
project(CondaRuntimeLinkProbe LANGUAGES C CXX)
include("${FREECAD_REPO}/cMake/FreeCAD_Helpers/CompilerChecksAndSetups.cmake")
include("${FREECAD_REPO}/cMake/FreeCAD_Helpers/SetGlobalCompilerAndLinkerSettings.cmake")
CompilerChecksAndSetups()
if(FAKE_QT6_LIB)
    add_library(Qt6::Core SHARED IMPORTED)
    if(FAKE_QT6_CONFIG)
        set_property(TARGET Qt6::Core PROPERTY IMPORTED_CONFIGURATIONS RELEASE)
        set_target_properties(Qt6::Core PROPERTIES
            IMPORTED_LOCATION_RELEASE "${FAKE_QT6_LIB}")
    else()
        set_target_properties(Qt6::Core PROPERTIES IMPORTED_LOCATION "${FAKE_QT6_LIB}")
    endif()
endif()
SetGlobalCompilerAndLinkerSettings()
add_library(FreeCADApp SHARED app.cpp)
add_executable(FreeCADCmd main.cpp)
target_link_libraries(FreeCADCmd PRIVATE FreeCADApp)
if(FAKE_QT6_LINK_LIB)
    target_link_libraries(FreeCADCmd PRIVATE "${FAKE_QT6_LINK_LIB}")
endif()
"""

OLD_ABI = "int fc_abi_base(void) { return 1; }\n"
NEW_ABI = OLD_ABI + "int fc_cxa_call_terminate(void) { return 42; }\n"
NEW_ABI_VER = (
    "FC_CXXABI_1.3 { global: fc_abi_base; local: *; };\n"
    "FC_CXXABI_1.3.15 { global: fc_cxa_call_terminate; } FC_CXXABI_1.3;\n"
)
FAKE_QT_C = (
    "int fc_cxa_call_terminate(void);\n"
    "int fake_qt_core_init(void) { return fc_cxa_call_terminate(); }\n"
)


def write_exe(path, content):
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(content, encoding="utf-8")
    path.chmod(0o755)


def quote(value):
    return "'" + value.replace("'", "'\"'\"'") + "'"


@unittest.skipUnless(sys.platform.startswith("linux"), "Linux Conda runtime behavior")
class CondaCxxRuntimeLinkTests(unittest.TestCase):
    def setUp(self):
        self.cmake = shutil.which("cmake")
        self.ninja = shutil.which("ninja")
        self.make = shutil.which("make")
        self.cxx = shutil.which("g++") or shutil.which("clang++")
        self.cc = shutil.which("gcc") or shutil.which("clang")
        self.assertIsNotNone(self.cmake, "cmake is required")
        self.assertTrue(self.ninja or self.make, "ninja or make is required")
        self.assertIsNotNone(self.cxx, "C++ compiler is required")
        self.assertIsNotNone(self.cc, "C compiler is required")
        self.tmp = tempfile.TemporaryDirectory(prefix="freecad-conda-cxxrt-")
        self.addCleanup(self.tmp.cleanup)
        self.root = Path(self.tmp.name)
        self.src = self.root / "source"
        (self.src / "cMake").mkdir(parents=True)
        (self.src / "src").mkdir(parents=True)
        (self.src / "cMake/ConfigureChecks.cmake").write_text("# stub\n", encoding="utf-8")
        shutil.copy2(ROOT / "src/config.h.cmake", self.src / "src/config.h.cmake")
        (self.src / "CMakeLists.txt").write_text(FIXTURE, encoding="utf-8")
        (self.src / "app.cpp").write_text("int app_symbol() { return 7; }\n", encoding="utf-8")
        (self.src / "main.cpp").write_text(
            "int app_symbol();\n"
            "#ifdef USE_FAKE_QT\n"
            'extern "C" int fake_qt_core_init();\n'
            "#endif\n"
            "int main() {\n"
            "    int v = app_symbol();\n"
            "#ifdef USE_FAKE_QT\n"
            "    v += fake_qt_core_init();\n"
            "#endif\n"
            "    return v == 0 ? 1 : 0;\n"
            "}\n",
            encoding="utf-8",
        )
        self.base_env = os.environ.copy()
        for key in (
            "CONDA_PREFIX", "CMAKE_PREFIX_PATH", "CC", "CXX",
            "LDFLAGS", "CFLAGS", "CXXFLAGS",
            "CMAKE_C_COMPILER_LAUNCHER", "CMAKE_CXX_COMPILER_LAUNCHER",
        ):
            self.base_env.pop(key, None)
        proc = subprocess.run(
            [self.cxx, "-print-file-name=libstdc++.so.6"],
            env=self.base_env, text=True, capture_output=True, check=True,
        )
        self.host_libstdcxx = Path(proc.stdout.strip()).resolve()
        self.assertTrue(self.host_libstdcxx.is_file(), proc.stdout)

    def build_so(self, out, soname, source, version=None, extra=()):
        work = self.root / ("work-" + out.name.replace(" ", "_"))
        work.mkdir(parents=True, exist_ok=True)
        src = work / (out.name + ".c")
        src.write_text(source, encoding="utf-8")
        cmd = [self.cc, "-shared", "-fPIC", str(src), f"-Wl,-soname,{soname}"]
        if version is not None:
            ver = work / (out.name + ".ver")
            ver.write_text(version, encoding="utf-8")
            cmd.append(f"-Wl,--version-script={ver}")
        out.parent.mkdir(parents=True, exist_ok=True)
        subprocess.run(cmd + list(extra) + ["-o", str(out)],
                       env=self.base_env, check=True)

    def make_prefix(self, prefix, *, conda_meta=True, libstdcxx=True, abi=False):
        if conda_meta:
            (prefix / "conda-meta").mkdir(parents=True, exist_ok=True)
        lib = prefix / "lib"
        gcc = lib / "gcc/x86_64-conda-linux-gnu/13.4.0"
        gcc.mkdir(parents=True, exist_ok=True)
        info = {"prefix": prefix, "lib": lib, "gcc": gcc}
        if abi:
            old = gcc / "libfc_cxxrt.so.6"
            self.build_so(old, "libfc_cxxrt.so.6", OLD_ABI,
                          "FC_CXXABI_1.3 { global: fc_abi_base; local: *; };\n")
            new = lib / "libfc_cxxrt.so.6"
            self.build_so(new, "libfc_cxxrt.so.6", NEW_ABI, NEW_ABI_VER)
            (gcc / "libstdc++.so").write_text(
                f'INPUT("{self.host_libstdcxx}" "{old}")\n', encoding="utf-8")
            if libstdcxx:
                (lib / "libstdc++.so").write_text(
                    f'INPUT("{self.host_libstdcxx}" "{new}")\n', encoding="utf-8")
            qt = lib / "libfc_fake_qt6core.so.6.11.2"
            self.build_so(qt, "libfc_fake_qt6core.so.6", FAKE_QT_C, extra=[str(new)])
            (lib / "libfc_fake_qt6core.so.6").symlink_to(qt.name)
            info.update(qt_lib=qt, new_so=new, old_so=old)
        elif libstdcxx:
            (lib / "libstdc++.so").write_text(
                f'INPUT("{self.host_libstdcxx}")\n', encoding="utf-8")
        driver = prefix / "bin/cxx-driver"
        write_exe(driver, (
            "#!/bin/sh\nlinking=1\nfor arg in \"$@\"; do case \"$arg\" in\n"
            "  -c|-E|-S|--version|-dumpversion|-dumpmachine) linking=0 ;;\n"
            "esac; done\n"
            'if [ "$linking" -eq 1 ]; then\n'
            f'  exec {quote(self.cxx)} "$@" '
            f'-L{quote(str(gcc))} -L{quote(str(lib))}\n'
            f'else exec {quote(self.cxx)} "$@"\nfi\n'))
        info["driver"] = driver
        return info

    def configure(self, name, cxx, args=(), env=None):
        build = self.root / f"build-{name}"
        run_env = dict(self.base_env, **(env or {}))
        generator = "Ninja" if self.ninja else "Unix Makefiles"
        cmd = [
            self.cmake, "-S", str(self.src), "-B", str(build), "-G", generator,
            f"-DFREECAD_REPO={ROOT}",
            f"-DCMAKE_C_COMPILER={self.cc}", f"-DCMAKE_CXX_COMPILER={cxx}",
            *args,
        ]
        proc = subprocess.run(cmd, env=run_env, text=True, capture_output=True)
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        links = {}
        if self.ninja:
            out = subprocess.run([self.ninja, "-C", str(build), "-t", "commands"],
                                 env=run_env, text=True, capture_output=True,
                                 check=True).stdout
            for line in out.splitlines():
                tokens = shlex.split(line)
                if "-o" not in tokens:
                    continue
                target = tokens[tokens.index("-o") + 1]
                if target in ("FreeCADCmd", "libFreeCADApp.so"):
                    name_key = "FreeCADCmd" if target == "FreeCADCmd" else "FreeCADApp"
                    links[name_key] = tokens
        else:
            for target in ("FreeCADCmd", "FreeCADApp"):
                link_txt = build / "CMakeFiles" / f"{target}.dir" / "link.txt"
                if link_txt.is_file():
                    links[target] = shlex.split(link_txt.read_text(encoding="utf-8"))
        self.assertEqual(set(links), {"FreeCADCmd", "FreeCADApp"}, str(build))
        return build, links

    def assert_link(self, links, prefix, count=1, forbidden=()):
        want = f"-L{prefix / 'lib'}"
        for target, tokens in links.items():
            with self.subTest(target=target):
                self.assertEqual(tokens.count(want), count, f"{target}: {tokens}")
                for bad in forbidden:
                    self.assertNotIn(f"-L{bad / 'lib'}", tokens, f"{target}: {tokens}")

    def build_cmd(self, build, env=None):
        built = subprocess.run(
            [self.cmake, "--build", str(build), "--target", "FreeCADCmd"],
            env=dict(self.base_env, **(env or {})), text=True, capture_output=True)
        self.assertEqual(built.returncode, 0, built.stdout + built.stderr)

    def test_direct_and_symlinked_compiler(self):
        env = self.make_prefix(self.root / "conda-direct")
        _, links = self.configure("direct", env["driver"])
        self.assert_link(links, env["prefix"])
        shim = self.root / "shim-bin/clang++"
        shim.parent.mkdir()
        shim.symlink_to(env["driver"])
        _, links = self.configure("symlink", shim)
        self.assert_link(links, env["prefix"])

    def test_wrapped_compiler_with_prefix_and_runtime_link(self):
        env = self.make_prefix(self.root / "conda env with spaces", abi=True)
        wrapper = self.root / "job-197/clangxx-gated"
        write_exe(wrapper, f"#!/bin/sh\nexec {quote(str(env['driver']))} \"$@\"\n")
        build, links = self.configure(
            "wrapped-prefix", wrapper,
            [f"-DCMAKE_PREFIX_PATH={env['prefix']}",
             "-DCMAKE_CXX_FLAGS=-DUSE_FAKE_QT", "-DFAKE_QT6_CONFIG=ON",
             f"-DFAKE_QT6_LINK_LIB={env['qt_lib']}"])
        self.assert_link(links, env["prefix"])
        self.build_cmd(build)
        ran = subprocess.run(
            [str(build / "FreeCADCmd")],
            env=dict(self.base_env, LD_LIBRARY_PATH=f"{build}:{env['lib']}"),
            text=True, capture_output=True)
        self.assertEqual(ran.returncode, 0, ran.stdout + ran.stderr)

    def test_wrapped_compiler_without_prefix_uses_implicit_dirs(self):
        env = self.make_prefix(self.root / "conda-implicit", abi=True)
        wrapper = self.root / "job-184/clangxx-gated"
        write_exe(wrapper, f"#!/bin/sh\nexec {quote(str(env['driver']))} \"$@\"\n")
        build, links = self.configure(
            "wrapped-implicit", wrapper,
            ["-DCMAKE_CXX_FLAGS=-DUSE_FAKE_QT",
             f"-DFAKE_QT6_LINK_LIB={env['qt_lib']}"])
        self.assert_link(links, env["prefix"])
        self.build_cmd(build)

    def test_host_compiler_prefix_hints_and_qt_target(self):
        env = self.make_prefix(self.root / "conda-host")
        fake_qt = env["lib"] / "libQt6Core.so.6.11.2"
        fake_qt.write_bytes(b"")
        cfg_dir = env["lib"] / "cmake/Qt6Core"
        cfg_dir.mkdir(parents=True)
        cases = (
            ("prefix-var", [f"-DCMAKE_PREFIX_PATH={self.root / 'missing'};{env['prefix']}"], {}),
            ("prefix-env", [], {"CMAKE_PREFIX_PATH": f"{self.root / 'missing'}:{env['prefix']}"}),
            ("qt-direct", ["-DFAKE_QT6_LIB=" + str(fake_qt)], {}),
            ("qt-config", ["-DFAKE_QT6_LIB=" + str(fake_qt), "-DFAKE_QT6_CONFIG=ON"], {}),
            ("qt-dir-var", [f"-DQt6Core_DIR={cfg_dir}"], {}),
        )
        for name, args, extra_env in cases:
            with self.subTest(case=name):
                _, links = self.configure(name, self.cxx, args, extra_env)
                self.assert_link(links, env["prefix"])

    def test_build_with_conda_env_fallback_and_dedup(self):
        env = self.make_prefix(self.root / "conda-env")
        fake_qt = env["lib"] / "libQt6Core.so.6.11.2"
        fake_qt.write_bytes(b"")
        _, links = self.configure(
            "env-fallback", self.cxx, ["-DBUILD_WITH_CONDA=ON"],
            {"CONDA_PREFIX": str(env["prefix"])})
        self.assert_link(links, env["prefix"])
        alias = self.root / "conda-alias"
        alias.symlink_to(env["prefix"])
        _, links = self.configure(
            "dedup", self.cxx,
            [f"-DCMAKE_PREFIX_PATH={alias}", "-DBUILD_WITH_CONDA=ON",
             f"-DFAKE_QT6_LIB={fake_qt}"],
            {"CONDA_PREFIX": str(env["prefix"])})
        want = {f"-L{env['lib']}", f"-L{alias / 'lib'}"}
        for target, tokens in links.items():
            with self.subTest(target=target):
                self.assertEqual(len(want.intersection(tokens)), 1, tokens)
                self.assertEqual(sum(tokens.count(item) for item in want), 1, tokens)

    def test_split_prefixes_prefer_qt_host_prefix(self):
        build_env = self.make_prefix(self.root / "conda-build")
        host_env = self.make_prefix(self.root / "conda-host")
        _, links = self.configure(
            "split", build_env["driver"],
            [f"-DCMAKE_PREFIX_PATH={host_env['prefix']}"])
        self.assert_link(links, host_env["prefix"], forbidden=(build_env["prefix"],))
        fake_qt = host_env["lib"] / "libQt6Core.so.6.11.2"
        fake_qt.write_bytes(b"")
        _, links = self.configure(
            "split-late", build_env["driver"], [f"-DFAKE_QT6_LIB={fake_qt}"])
        host = f"-L{host_env['lib']}"
        build = f"-L{build_env['lib']}"
        for target, tokens in links.items():
            with self.subTest(target=target):
                self.assertEqual(tokens.count(host), 1, tokens)
                self.assertIn(build, tokens)
                self.assertLess(tokens.index(host), tokens.index(build), tokens)

    def test_negative_controls_do_not_add_link_option(self):
        env = self.make_prefix(self.root / "conda-ambient")
        _, links = self.configure(
            "ambient", self.cxx, ["-DBUILD_WITH_CONDA=OFF"],
            {"CONDA_PREFIX": str(env["prefix"])})
        self.assert_link(links, env["prefix"], count=0)
        base_env = self.make_prefix(self.root / "miniforge-base")
        child = self.make_prefix(base_env["prefix"] / "envs/no-stdcxx",
                                 conda_meta=True, libstdcxx=False)
        _, links = self.configure(
            "nested", self.cxx, [f"-DCMAKE_PREFIX_PATH={child['prefix']}"])
        self.assert_link(links, child["prefix"], count=0,
                         forbidden=(base_env["prefix"],))
        non_conda = self.make_prefix(self.root / "non-conda", conda_meta=False)
        _, links = self.configure(
            "non-conda", self.cxx, [f"-DCMAKE_PREFIX_PATH={non_conda['prefix']}"])
        self.assert_link(links, non_conda["prefix"], count=0)


if __name__ == "__main__":
    unittest.main()

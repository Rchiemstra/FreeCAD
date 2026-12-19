# SPDX-License-Identifier: LGPL-2.1-or-later
"""Configure the real Main targets with lightweight build prerequisites."""
from pathlib import Path
import subprocess
import sys
import tempfile


FIXTURE = '''
cmake_minimum_required(VERSION 3.16)
project(FreeCADCmdPivyDependency LANGUAGES CXX)
set(CMAKE_INSTALL_BINDIR bin)
set(CMAKE_INSTALL_LIBDIR lib)
set(BUILD_DYNAMIC_LINK_PYTHON ON)
set(BUILD_TEST ON)
add_library(FreeCADApp INTERFACE)
add_library(FreeCADGui INTERFACE)
add_custom_target(TestSources)
add_custom_target(TestGuiSources)
if(BUNDLED_PIVY)
    add_custom_target(pivy)
endif()
function(target_compile_warn_error target)
endfunction()
function(SET_BIN_DIR target)
endfunction()
function(SET_PYTHON_PREFIX_SUFFIX target)
endfunction()
add_subdirectory("${FREECAD_SOURCE}/src/Main" main)
foreach(target FreeCADMain FreeCADMainCmd FreeCADMainPy)
    if(TARGET ${target})
        get_target_property(dependencies ${target} MANUALLY_ADDED_DEPENDENCIES)
        if(NOT dependencies)
            set(dependencies "")
        endif()
        file(WRITE "${CMAKE_BINARY_DIR}/${target}.dependencies.txt" "${dependencies}")
    endif()
endforeach()
'''


def main():
    source, cmake = sys.argv[1:]
    source = str(Path(source).resolve())
    with tempfile.TemporaryDirectory(prefix="freecad-cmd-dependency-") as directory:
        fixture = Path(directory)
        (fixture / "CMakeLists.txt").write_text(FIXTURE, encoding="utf-8")
        for name, gui, bundled in (
            ("bundled", "ON", "ON"),
            ("external", "ON", "OFF"),
            ("headless_bundled", "OFF", "ON"),
            ("headless", "OFF", "OFF"),
        ):
            build = fixture / name
            subprocess.run(
                [
                    cmake,
                    "-S", str(fixture),
                    "-B", str(build),
                    f"-DFREECAD_SOURCE={source}",
                    f"-DBUILD_GUI={gui}",
                    f"-DBUNDLED_PIVY={bundled}",
                ],
                check=True,
            )
            targets = [("FreeCADMainCmd", True), ("FreeCADMainPy", False)]
            if gui == "ON":
                targets.insert(0, ("FreeCADMain", True))
            elif (build / "FreeCADMain.dependencies.txt").exists():
                raise AssertionError(f"{name}: FreeCADMain should not exist without BUILD_GUI")
            for target, expects_test_sources in targets:
                raw = (build / f"{target}.dependencies.txt").read_text(encoding="utf-8")
                dependencies = {dep for dep in raw.split(";") if dep}
                if (expects_test_sources and "TestSources" not in dependencies) or (
                    ("pivy" in dependencies) != (bundled == "ON")
                ):
                    raise AssertionError(f"{name}: unexpected {target} dependencies {dependencies}")
            print(f"{name}: Main target dependencies match", flush=True)


if __name__ == "__main__":
    main()

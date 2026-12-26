# SPDX-License-Identifier: LGPL-2.1-or-later

# Helper executable for the cross-process save-lock anchor gate.
#
# The lock that guards a save is half process-local mutex and half kernel
# byte-range lock. Only the kernel half arbitrates between processes, and POSIX
# record locks never conflict within one process, so the contract is invisible
# to any in-process test. save_lock_anchor_gate.py drives several of these
# helpers against one destination to measure it.
add_executable(save_lock_probe save_lock_probe.cpp)

# FreeCADApp leaves Python symbols undefined when BUILD_DYNAMIC_LINK_PYTHON is
# OFF. This helper is not a gtest runner, so it is not in that keep_python_linked
# loop; link libpython here and stop --as-needed from dropping it.
target_link_libraries(save_lock_probe PRIVATE
    ${Python3_LIBRARIES}
    FreeCADApp
)
keep_python_linked(save_lock_probe)

target_compile_definitions(save_lock_probe PRIVATE FREECAD_DOCUMENTFILEWRITER_TEST_API)

if(WIN32)
    set_target_properties(save_lock_probe PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)
else()
    set_target_properties(save_lock_probe PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/tests)
endif()

# The Python driver exercises the helper, so a gtest runner consumes it and the
# diff-coverage gate can run the gate whenever save_lock_probe changes.
add_executable(save_lock_probe_tests_run save_lock_probe_tests.cpp)
add_dependencies(save_lock_probe_tests_run save_lock_probe)
target_link_libraries(save_lock_probe_tests_run PRIVATE GTest::gtest_main)
target_compile_definitions(save_lock_probe_tests_run PRIVATE
    SAVE_LOCK_ANCHOR_GATE="${CMAKE_SOURCE_DIR}/tests/filesystem/save_lock_anchor_gate.py"
    SAVE_LOCK_ANCHOR_PYTHON="${Python3_EXECUTABLE}")
if(WIN32)
    set_target_properties(save_lock_probe_tests_run PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)
else()
    set_target_properties(save_lock_probe_tests_run PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/tests)
endif()

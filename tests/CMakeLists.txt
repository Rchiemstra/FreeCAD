# SPDX-License-Identifier: LGPL-2.1-or-later

if(WIN32)
    add_definitions(-DCOIN_DLL)
endif(WIN32)

include_directories(
    ${CMAKE_CURRENT_SOURCE_DIR}
)

set(CMAKE_AUTOMOC ON)

# With BUILD_DYNAMIC_LINK_PYTHON OFF the FreeCAD libraries do not link against Python: they
# resolve the Python symbols at load time from the executable hosting them. A test runner must
# therefore keep libpython in its own link. GNU ld's default --as-needed drops a library nothing
# on the link line references yet (and ignores -u for that decision), so disable it here.
function(keep_python_linked _target)
    if(NOT BUILD_DYNAMIC_LINK_PYTHON)
        if(APPLE)
            target_link_options(${_target} PRIVATE "LINKER:-u,_PyBaseObject_Type")
        elseif(UNIX)
            target_link_options(${_target} PRIVATE "LINKER:--no-as-needed")
        endif()
    endif()
endfunction()

function(setup_qt_test)
    foreach(_testname ${ARGN})
        add_executable(${_testname}_Tests_run ${_testname}.cpp)
        add_test(NAME ${_testname}_Tests_run COMMAND ${_testname}_Tests_run)

        if(NOT BUILD_DYNAMIC_LINK_PYTHON)
            list(APPEND ${_testname}_LIBS
                ${Python3_LIBRARIES}
            )
        endif()

        target_include_directories(${_testname}_Tests_run PUBLIC
            SYSTEM
            ${QtTest_INCLUDE_DIRS})
        target_link_libraries(${_testname}_Tests_run
            FreeCADApp
            FreeCADGui
            ${QtTest_LIBRARIES}
            ${${_testname}_LIBS})
        keep_python_linked(${_testname}_Tests_run)

        if(WIN32)
            set_target_properties(${_testname}_Tests_run PROPERTIES
                RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)
            set_tests_properties(${_testname}_Tests_run PROPERTIES
                LABELS "Qt"
                ENVIRONMENT "QT_QPA_PLATFORM=offscreen"
                ENVIRONMENT_MODIFICATION "${_test_env_mod}")
        else()
            set_target_properties(${_testname}_Tests_run PROPERTIES
                RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/tests)
            set_tests_properties(${_testname}_Tests_run PROPERTIES
                LABELS "Qt"
                ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
        endif()
    endforeach()
endfunction()

set(TestExecutables
    App_tests_run
    Base_tests_run
    FastSignals_tests_run
    Zipios_tests_run
)

# NOTE: The following tests don't yet run on Windows because they can't find the *.pyd files needed by each FreeCAD
# module.

if(BUILD_GUI)
    list (APPEND TestExecutables Gui_tests_run GuiShutdown_tests_run ViewDropDocking_tests_run)
endif()
if(BUILD_ASSEMBLY)
    list (APPEND TestExecutables Assembly_tests_run)
    if(BUILD_GUI)
        list (APPEND TestExecutables AssemblyGui_tests_run AssemblyDragGui_tests_run)
    endif()
endif(BUILD_ASSEMBLY)
if(BUILD_CAM)
    list (APPEND TestExecutables CAM_tests_run)
endif(BUILD_CAM)
if(BUILD_FEM)
    list (APPEND TestExecutables Fem_tests_run)
endif()
if(BUILD_INSPECTION)
    list (APPEND TestExecutables Inspection_tests_run)
endif()
if(BUILD_MATERIAL)
    list (APPEND TestExecutables Material_tests_run)
endif(BUILD_MATERIAL)
if(BUILD_MEASURE)
    list (APPEND TestExecutables Measure_tests_run)
endif(BUILD_MEASURE)
if(BUILD_MESH)
    list (APPEND TestExecutables Mesh_tests_run)
    if(BUILD_GUI)
        list (APPEND TestExecutables MeshGui_tests_run)
    endif()
endif(BUILD_MESH)
if(BUILD_MESH_PART)
    list (APPEND TestExecutables MeshPart_tests_run)
endif(BUILD_MESH_PART)
if(BUILD_PART)
    list (APPEND TestExecutables Part_tests_run)
endif(BUILD_PART)
if(BUILD_PART_DESIGN)
    list (APPEND TestExecutables PartDesign_tests_run)
endif(BUILD_PART_DESIGN)
if(BUILD_POINTS)
    list (APPEND TestExecutables Points_tests_run)
endif(BUILD_POINTS)
if(BUILD_ROBOT AND EIGEN3_FOUND)
    list (APPEND TestExecutables Robot_tests_run)
endif()
if(BUILD_SKETCHER)
    list (APPEND TestExecutables Sketcher_tests_run)
endif(BUILD_SKETCHER)
if(BUILD_SPREADSHEET)
    list (APPEND TestExecutables Spreadsheet_tests_run)
endif()
if(BUILD_START)
    list (APPEND TestExecutables Start_tests_run)
endif()
if(BUILD_TECHDRAW)
    list (APPEND TestExecutables TechDraw_tests_run)
endif(BUILD_TECHDRAW)

# -------------------------

# On Windows, DLLs must be on PATH for test executables to load them.
# Third-party DLLs live in conda/pixi Library/bin, FreeCAD core DLLs in bin/,
# and module DLLs (.pyd) in Mod/*/ subdirectories.
if(WIN32)
    set(_test_env_mod "PATH=path_list_prepend:${CMAKE_BINARY_DIR}/bin")
    cmake_path(GET CMAKE_PREFIX_PATH PARENT_PATH _conda_prefix)
    if(EXISTS "${_conda_prefix}/Library/bin")
        list(APPEND _test_env_mod "PATH=path_list_prepend:${_conda_prefix}/Library/bin")
    elseif(EXISTS "${CMAKE_PREFIX_PATH}/bin")
        list(APPEND _test_env_mod "PATH=path_list_prepend:${CMAKE_PREFIX_PATH}/bin")
    endif()
    file(GLOB _mod_dirs LIST_DIRECTORIES true "${CMAKE_BINARY_DIR}/Mod/*")
    foreach(_mod_dir ${_mod_dirs})
        if(IS_DIRECTORY "${_mod_dir}")
            list(APPEND _test_env_mod "PATH=path_list_prepend:${_mod_dir}")
        endif()
    endforeach()
endif()

add_test(NAME FreeCADCmd.ResponseFile
    COMMAND ${CMAKE_COMMAND}
        "-DFREECAD_CMD=$<TARGET_FILE:FreeCADMainCmd>"
        "-DWORK_DIR=${CMAKE_CURRENT_BINARY_DIR}/response-file-test"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/FreeCADCmdResponseFile.cmake")
if(WIN32)
    set_tests_properties(FreeCADCmd.ResponseFile PROPERTIES
        ENVIRONMENT_MODIFICATION "${_test_env_mod}")
endif()

add_subdirectory(src)
add_subdirectory(filesystem)

include(GoogleTest)
set(CMAKE_GTEST_DISCOVER_TESTS_DISCOVERY_MODE PRE_TEST)

set(_command_line_characterization_args
    --freecadcmd "$<TARGET_FILE:FreeCADMainCmd>"
)
if(BUILD_GUI)
    list(APPEND _command_line_characterization_args
        --freecad "$<TARGET_FILE:FreeCADMain>"
    )
endif()
add_test(
    NAME CommandLine_characterization
    COMMAND
        "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/command_line_characterization.py"
        ${_command_line_characterization_args}
)
unset(_command_line_characterization_args)
if(WIN32)
    set_tests_properties(CommandLine_characterization PROPERTIES
        ENVIRONMENT_MODIFICATION "${_test_env_mod}")
endif()

foreach (exe ${TestExecutables})
    keep_python_linked(${exe})
    if(WIN32)
        if(CMAKE_CONFIGURATION_TYPES)
            set(OUTPUT_DIR ${CMAKE_BINARY_DIR}/bin)
            foreach(OUTPUT_CONFIG Debug Release RelWithDebInfo MinSizeRel)
                string(TOUPPER "${OUTPUT_CONFIG}" UPPER_CONFIG)
                set(CMAKE_RUNTIME_OUTPUT_DIRECTORY_${UPPER_CONFIG} ${OUTPUT_DIR}/${OUTPUT_CONFIG})
            endforeach()
        else()
            set_target_properties(${exe} PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)
            set_target_properties(${exe} PROPERTIES LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)
        endif()
        # gtest_discover_tests requires running the exe to list tests, which fails on Windows
        # because third-party DLLs are not on PATH during CMake script execution. Register each
        # test executable as a single ctest entry instead.
        add_test(NAME ${exe} COMMAND ${exe})
        set_tests_properties(${exe} PROPERTIES
            ENVIRONMENT_MODIFICATION "${_test_env_mod}")
    else()
        set_target_properties(${exe} PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/tests)
        # Every ctest call lists the tests of all executables first. The default limit of five
        # seconds is too short for the first start of a debug program on a busy CI host.
        gtest_discover_tests(${exe} DISCOVERY_TIMEOUT 60)
    endif()
endforeach()

# Named GUI builds must include the Material resource copy targets.
if(BUILD_GUI AND BUILD_MATERIAL)
    get_target_property(gui_dependencies FreeCADGui MANUALLY_ADDED_DEPENDENCIES)
    add_test(NAME FreeCADGui_material_resource_dependency
        COMMAND ${CMAKE_COMMAND} "-DGUI_DEPENDENCIES=${gui_dependencies}"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/GuiMaterialResourceDependency.cmake")
endif()

# Verify the named command-line target in both bundled and external builds.
add_test(NAME FreeCADCmd_pivy_target_dependency
    COMMAND ${Python3_EXECUTABLE}
        ${CMAKE_CURRENT_SOURCE_DIR}/test_cmd_pivy_target_dependency.py
        ${CMAKE_SOURCE_DIR} ${CMAKE_COMMAND})

# Check the normal command-line initialization, including the bundled Python binding.
if(TARGET pivy)
    add_test(NAME Pivy_header_generator_configure
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/test_pivy_generator_failure.py
            ${CMAKE_SOURCE_DIR}/src/3rdParty/pivy/CMakeLists.txt ${CMAKE_COMMAND})
    add_test(NAME FreeCADCmd_bundled_pivy_startup
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/test_cmd_bundled_pivy_startup.py
            $<TARGET_FILE:FreeCADMainCmd> ${CMAKE_BINARY_DIR}/Mod/pivy)
endif()

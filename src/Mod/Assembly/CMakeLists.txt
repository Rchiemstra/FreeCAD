# SPDX-License-Identifier: LGPL-2.1-or-later
# SPDX-FileNotice: Part of the FreeCAD project.

disable_occt8_deprecation_warnings()

if (NOT FREECAD_USE_EXTERNAL_ONDSELSOLVER)
include_directories(
    ${CMAKE_SOURCE_DIR}/src/3rdParty/OndselSolver
)
else ()
    check_include_file_cxx(OndselSolver/enum.h HAVE_ONDSELSOLVER_H)
    if (NOT HAVE_ONDSELSOLVER_H)
        message(FATAL_ERROR "FREECAD_USE_EXTERNAL_ONDSELSOLVER is set but the required system includes are not available")
    endif ()
endif ()

add_subdirectory(App)

if(BUILD_GUI)
    add_subdirectory(Gui)
endif(BUILD_GUI)

set(Assembly_Scripts
    Init.py
    CommandIsolate.py
    CommandCreateAssembly.py
    CommandCreateBom.py
    CommandInsertLink.py
    CommandInsertNewPart.py
    CommandExtractComponent.py
    ExtractComponent.py
    ExtractionShape.py
    CommandSolveAssembly.py
    CommandCreateJoint.py
    CommandCreateView.py
    CommandCreateSimulation.py
    CommandMotionInterference.py
    CommandCreateSnapshot.py
    CommandExportASMT.py
    CommandReviewNote.py
    TestAssemblyApp.py
    TestAssemblyWorkbench.py  # Compatibility import for TestComponentPattern
    JointObject.py
    ComponentPattern.py
    CommandComponentPattern.py
    AssemblyPreferences.py
    Preferences.py
    AssemblyImport.py
    WebotsExport.py
    SoSwitchMarker.py
    UtilsAssembly.py
)

if(BUILD_GUI)
    list (APPEND Assembly_Scripts InitGui.py TestAssemblyGui.py)
endif(BUILD_GUI)

INSTALL(
    FILES
    ${Assembly_Scripts}
    DESTINATION
    Mod/Assembly
)

SET(AssemblyScripts_SRCS
    Assembly/__init__.py
    Assembly/api.py
    Assembly/DragFeedback.py
    Assembly/MotionAllPairs.py
    Assembly/MotionCoverage.py
    Assembly/MotionInterference.py
    Assembly/MotionJointGrid.py
)


SET(AssemblyTests_SRCS
    AssemblyTests/__init__.py
    AssemblyTests/TestIsolateSelectionGui.py
    AssemblyTests/TestCore.py
    AssemblyTests/TestMotionInterference.py
    AssemblyTests/TestMotionInterferenceGui.py
    AssemblyTests/TestDragFeedbackGui.py
    AssemblyTests/TestExtractComponent.py
    AssemblyTests/TestComponentPattern.py
    AssemblyTests/TestJointEditorSwitch.py
    AssemblyTests/TestCommandCreateView.py
    AssemblyTests/TestCommandInsertLink.py
    AssemblyTests/TestCrossBodyDatumStaleness.py
    AssemblyTests/TestOverlayIconsAndOrigin.py
    AssemblyTests/TestWebotsExport.py
    AssemblyTests/TestReviewNotes.py
    AssemblyTests/TestReviewNotesIssues.py
    AssemblyTests/TestSimulationExport.py
    AssemblyTests/TestPreferencesImport.py
    AssemblyTests/mocks/__init__.py
    AssemblyTests/mocks/MockGui.py
)


SET(all_files
    ${AssemblyTests_SRCS}
    ${AssemblyScripts_SRCS}
)

ADD_CUSTOM_TARGET(AssemblyScripts ALL
    SOURCES ${all_files}
)

SET(test_files
    ${Assembly_Scripts}
    ${AssemblyTests_SRCS}
)

ADD_CUSTOM_TARGET(AssemblyTests ALL
    SOURCES ${test_files}
)

# Target AssemblyScripts handles copying AssemblyTests_SRCS and AssemblyScripts_SRCS
fc_copy_sources(AssemblyScripts "${CMAKE_BINARY_DIR}/Mod/Assembly" ${all_files})

# Target AssemblyTests should only handle copying the remaining Assembly_Scripts
# to avoid racing with AssemblyScripts over the same files.
fc_copy_sources(AssemblyTests "${CMAKE_BINARY_DIR}/Mod/Assembly" ${Assembly_Scripts})

# Ensure AssemblyScripts finishes its directory creation and copying before
# AssemblyTests begins.
add_dependencies(AssemblyTests AssemblyScripts)

INSTALL(
    FILES
        ${AssemblyTests_SRCS}
    DESTINATION
        Mod/Assembly/AssemblyTests
)
INSTALL(
    FILES
        ${AssemblyScripts_SRCS}
    DESTINATION
        Mod/Assembly/Assembly
)

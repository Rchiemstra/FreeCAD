# SPDX-License-Identifier: LGPL-2.1-or-later
# SPDX-FileNotice: Part of the FreeCAD project.

disable_occt8_deprecation_warnings()

add_subdirectory(App)
if(BUILD_GUI)
    add_subdirectory(Gui)
endif(BUILD_GUI)

set(Sketcher_Scripts
    Init.py
    SketcherExample.py
    TestSketcherApp.py
    Profiles.py
    SketchReferenceRepair.py
)

set(Sketcher_TestScripts
    SketcherTests/__init__.py
    SketcherTests/TestLinkedOffset.py
    SketcherTests/TestSketchFillet.py
    SketcherTests/TestSketchTrimDegenerate.py
    SketcherTests/TestSketcherSolver.py
    SketcherTests/TestSketchExpression.py
    SketcherTests/ExpressionDiagnosticsFixture.py
    SketcherTests/TestSketchExpressionDiagnostics.py
    SketcherTests/TestSketchDeltaPosition.py
    SketcherTests/TestSketchValidateCoincidents.py
    SketcherTests/TestSketchCarbonCopyReverseMapping.py
    SketcherTests/TestSketchCarbonCopyReverseMapping.FCStd
    SketcherTests/TestSketchInternalFaces.py
    SketcherTests/TestSketchEditFailures.py
    SketcherTests/TestSketchMalformedConstraints.py
    SketcherTests/TestSketcherEllipse.py
    SketcherTests/TestSketchExternalProjection.py
    SketcherTests/TestSketchReferenceRepair.py
)

if(BUILD_GUI)
    list (APPEND Sketcher_Scripts
          InitGui.py
          SketchReferenceRepairGui.py
          SketchReferenceReassignGui.py
          TestSketcherGui.py
    )
    list (APPEND Sketcher_TestScripts
          SketcherTests/TestConstraintPreselectionGui.py
          SketcherTests/TestDistanceLabelExtensionGui.py
          SketcherTests/TestConstraintCommandsGui.py
          SketcherTests/TestCoincidentCommandGui.py
          SketcherTests/TestCoincidentContextMenuGui.py
          SketcherTests/GuiTestCase.py
          SketcherTests/TestPlacementUpdate.py
          SketcherTests/TestOnViewParameterGui.py
          SketcherTests/TestSketcherOffsetGui.py
          SketcherTests/TestExternalFacePreselection.py
          SketcherTests/TestVisualLayerListGui.py
          SketcherTests/TestSketchExpressionDiagnosticsGui.py
          SketcherTests/TestViewSectionGui.py
          SketcherTests/TestSketchReferenceRepairGui.py
          SketcherTests/TestSketchEditCleanGui.py
          SketcherTests/TestSketchClipboardGui.py
          SketcherTests/TestCarbonCopyModelTreeDragging.py
          SketcherTests/TestConvertToNURBSGui.py
          SketcherTests/TestAttachmentSupport.py
    )
endif(BUILD_GUI)

set(Sketcher_Profiles
    ProfileLib/Hexagon.py
    ProfileLib/RegularPolygon.py
    ProfileLib/__init__.py
)

add_custom_target(SketcherScripts ALL
    SOURCES ${Sketcher_Scripts} ${Sketcher_Profiles} ${Sketcher_TestScripts}
)

fc_target_copy_resource(SketcherScripts
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_BINARY_DIR}/Mod/Sketcher
    ${Sketcher_Scripts}
    ${Sketcher_Profiles}
    ${Sketcher_TestScripts}
)

INSTALL(
    FILES
        ${Sketcher_Scripts}
    DESTINATION
        Mod/Sketcher
)

INSTALL(
    FILES
        ${Sketcher_Profiles}
    DESTINATION
        Mod/Sketcher/ProfileLib
)

INSTALL(
    FILES
        ${Sketcher_TestScripts}
    DESTINATION
        Mod/Sketcher/SketcherTests
       )

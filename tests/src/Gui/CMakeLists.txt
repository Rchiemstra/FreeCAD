# SPDX-License-Identifier: LGPL-2.1-or-later

add_subdirectory(Dialogs)
add_subdirectory(propertyeditor)

# These Qt components have no document dependency. Keep their input/lifetime
# and queued-wake regressions isolated from the complete native GUI test binary.
add_executable(ViewDropDocking_tests_run
        ViewDropDockingMain.cpp
        ViewDropDocking.cpp
        WslgMenu.cpp
        ${CMAKE_SOURCE_DIR}/src/Gui/FreeCADStyle.cpp
        ${CMAKE_SOURCE_DIR}/src/Gui/WslgMenu.cpp
        OpenGLViewportResize.cpp
        ${CMAKE_SOURCE_DIR}/src/Gui/OpenGLViewportResize.cpp)
target_include_directories(ViewDropDocking_tests_run PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_compile_definitions(ViewDropDocking_tests_run PRIVATE FreeCADGui_EXPORTS)
target_link_libraries(ViewDropDocking_tests_run PRIVATE
        GTest::gtest Qt6::Widgets Qt6::Test Qt6::OpenGLWidgets)

# Standard C++ GTest tests
add_executable(Gui_tests_run
        Assistant.cpp
        BitmapFactoryTest.cpp
        Camera.cpp
        BodyMaterial.cpp
        CollaborationCompatibilityAdapter.cpp
        CollaborationGuiTestHelpers.cpp
        CollaborationLinkReplayGuard.cpp
        CollaborationAuthorityRemoval.cpp
        CollaborationDomainIntegration.cpp
        CollaborationResponsiveness.cpp
        CollaborationViewIsolation.cpp
        CloseAllDocuments.cpp
        PersonalViewContext.cpp
        PropertyEditorPaint.cpp
        PropertyMutationCloseGuard.cpp
        PropertyMutationFrameState.cpp
        QtApplicationEnvironment.cpp
        PropertyEditorTransaction.cpp
        ExpressionDiagnosticsPresentation.cpp
        SharedPresentationCoordinator.cpp
        DocumentPresentationCache.cpp
        DocumentExternalChange.cpp
        DocumentRecovery.cpp
        BottomPanels.cpp
        DockWidget.cpp
        DockPlatformPlacement.cpp
        OverlayTitleBarDrag.cpp
        DocumentExecutionWaitTestHelpers.cpp
        DeferredDocumentObserverDelivery.cpp
        ApplicationExecLoopGil.cpp
        GuiApplicationLines.cpp
        GuiPythonGate.cpp
        DocumentObserverPython.cpp
        UpdateGuiThread.cpp
        ColorScaleOverlayTest.cpp
        FileDialog.cpp
        StyleParameters/DiagnosticsCapture.h
        StyleParameters/ValueMatchers.h
        StyleParameters/ValueMatchers.cpp
        StyleParameters/StyleParametersApplicationTest.cpp
        StyleParameters/ParserTest.cpp
        StyleParameters/ParserRobustnessTest.cpp
        StyleParameters/ParameterManagerTest.cpp
        StyleParameters/YamlParameterSourceTest.cpp
        StyleParameters/DiagnosticsTest.cpp
        StyleParameters/ValueAccessTest.cpp
        StyleParameters/EdgesTest.cpp
        StyleParameters/CornersTest.cpp
        StyleParameters/GradientTest.cpp
        StyleParameters/ColorShadingTest.cpp
        InputHintTest.cpp
        MainWindow.cpp
        MenuShortcuts.cpp
        MDIViewSmallArea.cpp
        TaskViewTest.cpp
        TreeDocumentRename.cpp
        TreeWidgetDestruction.cpp
        NotificationAreaReentrancy.cpp
        NotificationClipboardTest.cpp
        View3DCallbacks.cpp
        View3DInventorViewer.cpp
        SoftwareRendererWarning.cpp
        SoDatumLabel.cpp
        WindowLayout.cpp
        ViewProviderDoubleClick.cpp
        ViewProviderPythonRestore.cpp
        NativeGesturePinchTest.cpp
        NavigationAnimator.cpp
        MayaGestureNavigationStyleTest.cpp
        SoTransformDragger.cpp
        SoFCPlacementIndicatorKit.cpp
        NavigationStylePinchTest.cpp
        NavigationStyleWheelTest.cpp
        SelectionTest.cpp
        SelectionNestedSelectableTest.cpp
        SelectionPythonThread.cpp
        SelectionRecomputeDeletion.cpp
        SplashScreenThreadDispatch.cpp
        SoMouseWheelEventTest.cpp
        SwigModuleImport.cpp
)

qt_add_resources(Gui_tests_run "yaml_parameter_source"
    PREFIX "/style-parameters-tests"
    BASE "${CMAKE_CURRENT_SOURCE_DIR}/StyleParameters"
    FILES
        StyleParameters/f108-malformed-resource.yaml
        StyleParameters/f108-valid-resource.yaml
)

# Qt tests
setup_qt_test(ObjectSelection)
setup_qt_test(TranslatorLocale)
setup_qt_test(InputField)
setup_qt_test(QuantitySpinBox)
setup_qt_test(NumericLocaleConsumers)

target_include_directories(Gui_tests_run PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})

target_link_libraries(Gui_tests_run PRIVATE
    GTest::gmock_main
    ${Python3_LIBRARIES}
    ${QtTest_LIBRARIES}
    FreeCADApp
    FreeCADGui
)

if(TARGET MeasureGui)
    target_sources(Gui_tests_run PRIVATE
        ViewProviderMeasureLifetime.cpp
        ../Mod/Measure/Gui/TaskMeasure.cpp
    )
    target_link_libraries(Gui_tests_run PRIVATE MeasureGui)
endif()

if(TARGET SpreadsheetGui)
    target_sources(Gui_tests_run PRIVATE
        SpreadsheetPropertiesDialog.cpp
        SpreadsheetConfiguration.cpp
    )
    target_link_libraries(Gui_tests_run PRIVATE Spreadsheet SpreadsheetGui)
endif()

if(TARGET CAMSimulator)
    target_compile_definitions(Gui_tests_run PRIVATE FREECAD_TEST_CAM_SIMULATOR)
    target_link_libraries(Gui_tests_run PRIVATE CAMSimulator)
endif()

if(TARGET PartGui)
    target_sources(Gui_tests_run PRIVATE
        Placement.cpp
        ViewProviderCompound.cpp
    )
    target_link_libraries(Gui_tests_run PRIVATE PartGui)
    target_compile_definitions(Gui_tests_run PRIVATE FREECAD_TEST_PART_CAPTURE_CACHE)
endif()

if(TARGET PartDesignGui)
    add_dependencies(Gui_tests_run PartDesignGui)
    target_compile_definitions(Gui_tests_run PRIVATE FREECAD_TEST_PARTDESIGN_DATUM_EXTENTS)
endif()

target_compile_definitions(Gui_tests_run PRIVATE TEST_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
# The environment reads Gui::Application's own hook identity through the same
# private test accessor shape as the FreeCADApp tests.
target_compile_definitions(Gui_tests_run PRIVATE FREECAD_DOCUMENTFILEWRITER_TEST_API)

# The host-interpreter shutdown subprocess imports the built Python extensions.
add_dependencies(Gui_tests_run FreeCADMainPy FreeCADGuiPy)
target_compile_definitions(Gui_tests_run PRIVATE
    FREECAD_TEST_PY_MODULE_DIR="$<TARGET_FILE_DIR:FreeCADGuiPy>")

# Collaboration integration tests use the production isolated-recompute
# backend, which resolves only a trusted sibling FreeCADCmd executable.
add_dependencies(Gui_tests_run FreeCADMainCmd)
if(NOT WIN32)
    add_custom_command(TARGET Gui_tests_run POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "$<TARGET_FILE:FreeCADMainCmd>"
            "$<TARGET_FILE_DIR:Gui_tests_run>/$<TARGET_FILE_NAME:FreeCADMainCmd>")
endif()

if(WIN32)
    target_compile_definitions(Gui_tests_run PRIVATE QUARTER_DLL)
endif()

# Kept in its own process because it deliberately destroys the one supported
# MainWindow instance and verifies the QObject child-teardown path. The
# threaded GUI tests need a process that can observe no QApplication and can
# finalize its own interpreter.
add_executable(GuiShutdown_tests_run
    ThreadedGuiShutdown.cpp
    MainWindowShutdown.cpp
)
add_dependencies(GuiShutdown_tests_run FreeCADMainPy FreeCADGuiPy)
target_compile_definitions(GuiShutdown_tests_run PRIVATE
    FREECAD_TEST_PY_MODULE_DIR="$<TARGET_FILE_DIR:FreeCADGuiPy>")

# BUILD_DYNAMIC_LINK_PYTHON is OFF outside MSVC, so this process has to link
# libpython itself. keep_python_linked() runs for every TestExecutables entry.
target_link_libraries(GuiShutdown_tests_run PRIVATE
    GTest::gmock_main
    ${Python3_LIBRARIES}
    FreeCADApp
    FreeCADGui
)

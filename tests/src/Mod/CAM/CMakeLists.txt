add_subdirectory(App)

target_link_libraries(CAM_tests_run
    GTest::gtest_main
    ${Python3_LIBRARIES}
    Path
)

if(BUILD_GUI AND TARGET CAMSimulator)
    add_executable(CAMSegment_tests_run
        App/MillPathSegment.cpp
        ${CMAKE_SOURCE_DIR}/src/Mod/CAM/PathSimulator/AppGL/MillPathSegment.cpp
        ${CMAKE_SOURCE_DIR}/src/Mod/CAM/PathSimulator/AppGL/EndMill.cpp
    )
    target_include_directories(CAMSegment_tests_run PRIVATE ${CMAKE_SOURCE_DIR}/src)
    target_link_libraries(CAMSegment_tests_run PRIVATE GTest::gtest_main Qt6::Gui)

    target_sources(CAM_tests_run PRIVATE App/SimShape.cpp)
    target_link_libraries(CAM_tests_run CAMSimulator Qt6::Widgets Qt6::OpenGLWidgets)
endif()

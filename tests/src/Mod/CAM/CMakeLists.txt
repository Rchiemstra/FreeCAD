add_subdirectory(App)

target_link_libraries(CAM_tests_run
    GTest::gtest_main
    ${Python3_LIBRARIES}
    Path
)

if(BUILD_GUI AND TARGET CAMSimulator)
    target_sources(CAM_tests_run PRIVATE App/SimShape.cpp)
    target_link_libraries(CAM_tests_run CAMSimulator Qt6::Widgets Qt6::OpenGLWidgets)
endif()

add_subdirectory(App)

target_link_libraries(CAM_tests_run
    GTest::gtest_main
    ${Python3_LIBRARIES}
    Path
)

if(BUILD_GUI AND TARGET CAMSimulator)
    target_sources(CAM_tests_run PRIVATE App/GCodeParser.cpp)
    target_link_libraries(CAM_tests_run CAMSimulator)
endif()

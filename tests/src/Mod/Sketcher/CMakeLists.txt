# SPDX-License-Identifier: LGPL-2.1-or-later

add_subdirectory(App)

# Use the same nlohmann_json as Sketcher, not a copy that the system may provide.
target_include_directories(Sketcher_tests_run SYSTEM PRIVATE ${nlohmann_json_INCLUDE_DIRS})

target_link_libraries(Sketcher_tests_run
    GTest::gtest_main
    ${Python3_LIBRARIES}
    Sketcher
)

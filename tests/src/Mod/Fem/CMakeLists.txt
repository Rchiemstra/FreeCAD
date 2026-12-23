# SPDX-License-Identifier: LGPL-2.1-or-later

add_subdirectory(App)

target_link_libraries(Fem_tests_run
    GTest::gtest_main
    ${Python3_LIBRARIES}
    Fem
)
if(BUILD_FEM_VTK)
    target_link_libraries(Fem_tests_run VTK::CommonCore VTK::CommonDataModel)
endif()

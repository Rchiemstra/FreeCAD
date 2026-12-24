# SPDX-License-Identifier: LGPL-2.1-or-later

add_executable(MeshGui_tests_run
    MeshPropertyEditing.cpp
)

target_link_libraries(MeshGui_tests_run
    GTest::gtest_main
    ${Python3_LIBRARIES}
    Mesh
    MeshGui
    FreeCADGui
)

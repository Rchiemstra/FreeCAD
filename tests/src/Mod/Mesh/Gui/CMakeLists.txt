# SPDX-License-Identifier: LGPL-2.1-or-later

add_executable(MeshGui_tests_run
    MeshGuiMain.cpp
    MeshPropertyEditing.cpp
)

target_link_libraries(MeshGui_tests_run
    GTest::gtest
    ${Python3_LIBRARIES}
    Mesh
    MeshGui
    FreeCADGui
)

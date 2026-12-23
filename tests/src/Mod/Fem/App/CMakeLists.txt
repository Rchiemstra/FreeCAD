# SPDX-License-Identifier: LGPL-2.1-or-later

add_executable(Fem_tests_run PropertyFemMesh.cpp)
target_compile_definitions(Fem_tests_run PRIVATE
    FEM_TEST_MESH_PATH="${CMAKE_SOURCE_DIR}/src/Mod/Fem/femtest/data/mesh/tetra10_mesh.unv"
)
if(BUILD_FEM_VTK)
    target_sources(Fem_tests_run PRIVATE PropertyPostDataObject.cpp)
endif()

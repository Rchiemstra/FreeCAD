// SPDX-License-Identifier: LGPL-2.1-or-later

#include <gtest/gtest.h>
#include <fstream>
#include <memory>
#include <sstream>

#include <Base/Reader.h>
#include <Base/Writer.h>
#include <Mod/Fem/App/FemMesh.h>
#include <Mod/Fem/App/FemMeshProperty.h>
#include "src/App/InitApplication.h"

class FemMeshPropertyTest: public ::testing::Test
{
protected:
    static void SetUpTestSuite() { tests::initApplication(); }
};

TEST_F(FemMeshPropertyTest, RestoreSerializedMeshAndCopyPaste)
{
    std::ifstream input(FEM_TEST_MESH_PATH, std::ios::binary);
    ASSERT_TRUE(input.is_open());
    Base::Reader reader(input, "tetra10_mesh.unv", 1);
    Fem::PropertyFemMesh source;
    source.RestoreDocFile(reader);
    const auto info = source.getValue().getInfo();
    EXPECT_GT(info.numNode, 0);
    EXPECT_GT(info.numVolu, 0);

    Base::StringWriter writer;
    source.SaveDocFile(writer);
    ASSERT_FALSE(writer.getString().empty());
    std::istringstream saved(writer.getString());
    Base::Reader savedReader(saved, "FemMesh.unv", 1);
    Fem::PropertyFemMesh restored;
    restored.RestoreDocFile(savedReader);
    EXPECT_EQ(restored.getValue().getInfo().numNode, info.numNode);
    EXPECT_EQ(restored.getValue().getInfo().numVolu, info.numVolu);

    std::unique_ptr<App::Property> copy(source.Copy());
    Fem::PropertyFemMesh pasted;
    pasted.Paste(*copy);
    EXPECT_EQ(pasted.getValue().getInfo().numNode, info.numNode);
    EXPECT_EQ(pasted.getValue().getInfo().numVolu, info.numVolu);
}

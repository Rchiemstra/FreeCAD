// SPDX-License-Identifier: LGPL-2.1-or-later

#include "gtest/gtest.h"
#include <src/App/InitApplication.h>
#include <Mod/Mesh/App/MeshFeature.h>
#include <memory>

class MeshFeatureTest: public ::testing::Test
{
protected:
    static void SetUpTestSuite()
    {
        tests::initApplication();
    }

    void SetUp() override
    {}

    void TearDown() override
    {}
};

// NOLINTBEGIN(cppcoreguidelines-*,readability-*)
TEST_F(MeshFeatureTest, getElementTypes)
{
    Mesh::Feature mf;
    std::vector<const char*> types = mf.getElementTypes();

    EXPECT_EQ(types.size(), 2);
    EXPECT_STREQ(types[0], "Mesh");
    EXPECT_STREQ(types[1], "Segment");
}

TEST_F(MeshFeatureTest, getComplexElementTypes)
{
    Mesh::MeshObject mf;
    std::vector<const char*> types = mf.getElementTypes();

    EXPECT_EQ(types.size(), 2);
    EXPECT_STREQ(types[0], "Mesh");
    EXPECT_STREQ(types[1], "Segment");
}

TEST_F(MeshFeatureTest, NormalAndCurvaturePropertyValuesAndCopies)
{
    Mesh::PropertyNormalList normals;
    normals.setValue(Base::Vector3f(1, 0, 0));
    EXPECT_FLOAT_EQ(normals[0].x, 1.0F);
    normals.setValue(0, 1, 0);
    EXPECT_FLOAT_EQ(normals[0].y, 1.0F);
    normals.setValues({Base::Vector3f(0, 0, 1), Base::Vector3f(1, 0, 0)});
    std::unique_ptr<App::Property> normalCopy(normals.Copy());
    Mesh::PropertyNormalList restoredNormals;
    restoredNormals.Paste(*normalCopy);
    Base::Matrix4D identity;
    identity.setToUnity();
    restoredNormals.transformGeometry(identity);
    ASSERT_EQ(restoredNormals.getSize(), 2);
    EXPECT_FLOAT_EQ(restoredNormals[0].z, 1.0F);
    EXPECT_FLOAT_EQ(restoredNormals[1].x, 1.0F);

    Mesh::CurvatureInfo curvature;
    curvature.fMaxCurvature = 4.0F;
    curvature.fMinCurvature = 2.0F;
    curvature.cMaxCurvDir = Base::Vector3f(1, 0, 0);
    curvature.cMinCurvDir = Base::Vector3f(0, 1, 0);
    Mesh::PropertyCurvatureList curvatures;
    curvatures.setValue(curvature);
    EXPECT_FLOAT_EQ(curvatures[0].fMaxCurvature, 4.0F);
    curvatures.setValues({curvature, curvature});
    std::unique_ptr<App::Property> curvatureCopy(curvatures.Copy());
    Mesh::PropertyCurvatureList restoredCurvatures;
    restoredCurvatures.Paste(*curvatureCopy);
    restoredCurvatures.transformGeometry(identity);
    ASSERT_EQ(restoredCurvatures.getSize(), 2);
    EXPECT_FLOAT_EQ(restoredCurvatures[0].fMinCurvature, 2.0F);
    EXPECT_FLOAT_EQ(restoredCurvatures[0].cMaxCurvDir.x, 1.0F);
    EXPECT_FLOAT_EQ(restoredCurvatures[1].cMinCurvDir.y, 1.0F);
}

TEST_F(MeshFeatureTest, MaterialPropertyValuesAndCopy)
{
    Mesh::PropertyMaterial material;
    MeshCore::Material initial;
    initial.binding = MeshCore::MeshIO::PER_FACE;
    material.setValue(initial);
    EXPECT_EQ(material.getBinding(), MeshCore::MeshIO::PER_FACE);
    const std::vector<Base::Color> color {Base::Color(0.25F, 0.5F, 0.75F, 1.0F)};
    material.setAmbientColor(color);
    material.setDiffuseColor(color);
    material.setSpecularColor(color);
    material.setEmissiveColor(color);
    material.setShininess({0.4F});
    material.setTransparency({0.3F});
    material.setBinding(MeshCore::MeshIO::PER_VERTEX);
    ASSERT_EQ(material.getAmbientColor().size(), 1U);
    ASSERT_EQ(material.getDiffuseColor().size(), 1U);
    ASSERT_EQ(material.getSpecularColor().size(), 1U);
    ASSERT_EQ(material.getEmissiveColor().size(), 1U);
    EXPECT_EQ(material.getAmbientColor()[0].getPackedValue(), color[0].getPackedValue());
    EXPECT_EQ(material.getDiffuseColor()[0].getPackedValue(), color[0].getPackedValue());
    EXPECT_EQ(material.getSpecularColor()[0].getPackedValue(), color[0].getPackedValue());
    EXPECT_EQ(material.getEmissiveColor()[0].getPackedValue(), color[0].getPackedValue());
    EXPECT_EQ(material.getShininess(), (std::vector<float>{0.4F}));
    EXPECT_EQ(material.getTransparency(), (std::vector<float>{0.3F}));
    std::unique_ptr<App::Property> copy(material.Copy());
    Mesh::PropertyMaterial restored;
    restored.Paste(*copy);
    EXPECT_EQ(restored.getBinding(), MeshCore::MeshIO::PER_VERTEX);
    EXPECT_EQ(restored.getDiffuseColor()[0].getPackedValue(), color[0].getPackedValue());
    EXPECT_EQ(restored.getTransparency(), (std::vector<float>{0.3F}));
}

// NOLINTEND(cppcoreguidelines-*,readability-*)

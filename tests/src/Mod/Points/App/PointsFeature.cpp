// SPDX-License-Identifier: LGPL-2.1-or-later

#include "gtest/gtest.h"
#include <src/App/InitApplication.h>
#include <Mod/Points/App/PointsFeature.h>
#include <Base/Reader.h>
#include <Base/Writer.h>
#include <xercesc/util/PlatformUtils.hpp>
#include <sstream>
#include <Mod/Points/App/Properties.h>
#include <memory>

class PointsFeatureTest: public ::testing::Test
{
protected:
    static void SetUpTestSuite()
    {
        tests::initApplication();
        XERCES_CPP_NAMESPACE::XMLPlatformUtils::Initialize();
    }

    void SetUp() override
    {}

    void TearDown() override
    {}
};

// NOLINTBEGIN(cppcoreguidelines-*,readability-*)
TEST_F(PointsFeatureTest, getElementTypes)
{
    Points::Feature pf;
    std::vector<const char*> types = pf.getElementTypes();

    EXPECT_EQ(types.size(), 0);
}

TEST_F(PointsFeatureTest, getComplexElementTypes)
{
    Points::PointKernel pk;
    std::vector<const char*> types = pk.getElementTypes();

    EXPECT_EQ(types.size(), 0);
}

TEST_F(PointsFeatureTest, TypedPropertyValuesAndCopies)
{
    Points::PropertyGreyValueList grey;
    grey.setValue(0.25F);
    EXPECT_FLOAT_EQ(grey[0], 0.25F);
    grey.setValues({0.4F, 0.8F});
    std::unique_ptr<App::Property> greyCopy(grey.Copy());
    Points::PropertyGreyValueList restoredGrey;
    restoredGrey.Paste(*greyCopy);
    EXPECT_EQ(restoredGrey.getValues(), (std::vector<float>{0.4F, 0.8F}));

    Points::PropertyNormalList normals;
    normals.setValue(Base::Vector3f(1, 0, 0));
    EXPECT_FLOAT_EQ(normals[0].x, 1.0F);
    normals.setValue(0, 1, 0);
    EXPECT_FLOAT_EQ(normals[0].y, 1.0F);
    normals.setValues({Base::Vector3f(0, 0, 1), Base::Vector3f(1, 0, 0)});
    std::unique_ptr<App::Property> normalCopy(normals.Copy());
    Points::PropertyNormalList restoredNormals;
    restoredNormals.Paste(*normalCopy);
    Base::Matrix4D identity;
    identity.setToUnity();
    restoredNormals.transformGeometry(identity);
    ASSERT_EQ(restoredNormals.getSize(), 2);
    EXPECT_FLOAT_EQ(restoredNormals[0].z, 1.0F);
    EXPECT_FLOAT_EQ(restoredNormals[1].x, 1.0F);

    Points::CurvatureInfo curvature;
    curvature.fMaxCurvature = 4.0F;
    curvature.fMinCurvature = 2.0F;
    curvature.cMaxCurvDir = Base::Vector3f(1, 0, 0);
    curvature.cMinCurvDir = Base::Vector3f(0, 1, 0);
    Points::PropertyCurvatureList curvatures;
    curvatures.setValue(curvature);
    EXPECT_FLOAT_EQ(curvatures[0].fMaxCurvature, 4.0F);
    curvatures.setValues({curvature, curvature});
    std::unique_ptr<App::Property> curvatureCopy(curvatures.Copy());
    Points::PropertyCurvatureList restoredCurvatures;
    restoredCurvatures.Paste(*curvatureCopy);
    restoredCurvatures.transformGeometry(identity);
    ASSERT_EQ(restoredCurvatures.getSize(), 2);
    EXPECT_FLOAT_EQ(restoredCurvatures[0].fMinCurvature, 2.0F);
    EXPECT_FLOAT_EQ(restoredCurvatures[0].cMaxCurvDir.x, 1.0F);
    EXPECT_FLOAT_EQ(restoredCurvatures[1].cMinCurvDir.y, 1.0F);
}

TEST_F(PointsFeatureTest, PointKernelPropertyValueCopyAndRestore)
{
    Points::PointKernel points;
    points.setBasicPoints({Base::Vector3f(1, 2, 3), Base::Vector3f(4, 5, 6)});
    Points::PropertyPointKernel property;
    property.setValue(points);
    ASSERT_EQ(property.getValue().size(), 2U);
    EXPECT_DOUBLE_EQ(property.getValue().getPoint(0).x, 1.0);
    std::unique_ptr<App::Property> copy(property.Copy());
    Points::PropertyPointKernel restored;
    restored.Paste(*copy);
    Base::Matrix4D identity;
    identity.setToUnity();
    restored.transformGeometry(identity);
    ASSERT_EQ(restored.getValue().size(), 2U);
    EXPECT_DOUBLE_EQ(restored.getValue().getPoint(1).z, 6.0);

    Base::StringWriter binary;
    points.SaveDocFile(binary);
    std::istringstream input(binary.getString());
    Base::Reader reader(input, "Points.bin", 1);
    Points::PropertyPointKernel fromFile;
    fromFile.RestoreDocFile(reader);
    ASSERT_EQ(fromFile.getValue().size(), 2U);
    EXPECT_DOUBLE_EQ(fromFile.getValue().getPoint(1).y, 5.0);

    std::stringstream xml;
    xml << "<?xml version='1.0'?><Property><Points file='' mtrx='"
        << identity.toString() << "'/></Property>";
    Base::XMLReader xmlReader("Points.xml", xml);
    xmlReader.DocumentSchema = 4;
    fromFile.Restore(xmlReader);
    EXPECT_DOUBLE_EQ(fromFile.getTransform()[0][0], 1.0);
    EXPECT_EQ(fromFile.getValue().size(), 2U);
}

// NOLINTEND(cppcoreguidelines-*,readability-*)

// SPDX-License-Identifier: LGPL-2.1-or-later

#include "gtest/gtest.h"
#include <src/App/InitApplication.h>
#include <Mod/Mesh/App/MeshFeature.h>
#include <App/Application.h>
#include <App/Document.h>
#include <App/MutationClassification.h>
#include <Base/Exception.h>
#include <Base/Interpreter.h>
#include <Base/Tools.h>
#include <Base/Reader.h>
#include <Base/Writer.h>
#include <xercesc/util/PlatformUtils.hpp>
#include <sstream>
#include <memory>

class MeshFeatureTest: public ::testing::Test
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

TEST_F(MeshFeatureTest, AttachedNormalNotificationKeepsSetterAdmission)
{
    auto* document = App::GetApplication().newDocument("MeshPropertyNotification");
    ASSERT_NE(document, nullptr);
    const std::string name = document->getName();
    Base::ScopeGuard close([&] { App::GetApplication().closeDocument(name.c_str()); });
    auto* owner = document->addObject<App::DocumentObject>("Owner");
    ASSERT_NE(owner, nullptr);
    ASSERT_NO_THROW(Base::Interpreter().runString("import Mesh"));
    auto* property = dynamic_cast<Mesh::PropertyNormalList*>(
        owner->addDynamicProperty("Mesh::PropertyNormalList", "Normals"));
    ASSERT_NE(property, nullptr);

    unsigned int notifications = 0;
    auto connection = property->signalChanged.connect([&](const App::Property&) {
        ++notifications;
        EXPECT_THROW({
            App::beginAtomicPresentationMutationTarget(*document);
            App::endAtomicPresentationMutationTarget(*document);
        }, Base::RuntimeError);
    });
    Base::ScopeGuard disconnect([&] { connection.disconnect(); });
    property->setValue(0, 1, 0);
    EXPECT_EQ(notifications, 1U);
    ASSERT_EQ(property->getSize(), 1);
    EXPECT_FLOAT_EQ((*property)[0].y, 1.0F);
    EXPECT_NO_THROW({
        App::beginAtomicPresentationMutationTarget(*document);
        App::endAtomicPresentationMutationTarget(*document);
    });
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

TEST_F(MeshFeatureTest, MeshKernelPropertyValueCopyAndRestore)
{
    Mesh::MeshObject mesh;
    mesh.addFacet(MeshCore::MeshGeomFacet(Base::Vector3f(0, 0, 0),
                                         Base::Vector3f(1, 0, 0),
                                         Base::Vector3f(0, 1, 0)));
    Mesh::PropertyMeshKernel property;
    property.setValue(mesh);
    EXPECT_EQ(property.getValue().getKernel().CountFacets(), 1U);
    MeshCore::MeshKernel kernel = mesh.getKernel();
    property.setValue(kernel);
    EXPECT_EQ(property.getValue().getKernel().CountPoints(), 3U);
    Mesh::MeshObject swapped;
    property.swapMesh(swapped);
    EXPECT_EQ(property.getValue().getKernel().CountFacets(), 0U);
    EXPECT_EQ(swapped.getKernel().CountFacets(), 1U);
    property.swapMesh(swapped);
    MeshCore::MeshKernel swappedKernel;
    property.swapMesh(swappedKernel);
    EXPECT_EQ(property.getValue().getKernel().CountFacets(), 0U);
    property.swapMesh(swappedKernel);
    property.setValuePtr(new Mesh::MeshObject(mesh));
    EXPECT_EQ(property.getValue().getKernel().CountFacets(), 1U);
    property.setPointIndices({{0, Base::Vector3f(0, 0, 1)}});
    Base::Matrix4D identity;
    identity.setToUnity();
    property.transformGeometry(identity);
    std::unique_ptr<App::Property> copy(property.Copy());
    Mesh::PropertyMeshKernel restored;
    restored.Paste(*copy);
    EXPECT_EQ(restored.getValue().getKernel().CountFacets(), 1U);

    Base::StringWriter binary;
    property.SaveDocFile(binary);
    std::istringstream input(binary.getString());
    Base::Reader reader(input, "Mesh.bms", 1);
    Mesh::PropertyMeshKernel fromFile;
    fromFile.RestoreDocFile(reader);
    EXPECT_EQ(fromFile.getValue().getKernel().CountFacets(), 1U);

    Base::StringWriter xml;
    xml.setForceXML(true);
    property.Save(xml);
    EXPECT_NE(xml.getString().find("<Mesh>"), std::string::npos);
    EXPECT_NE(xml.getString().find("<Points Count=\"3\">"), std::string::npos);
    EXPECT_NE(xml.getString().find("<Faces Count=\"1\">"), std::string::npos);
    // Inline restore expects a file attribute and signed neighbor indices.
    std::stringstream xmlInput(
        "<?xml version='1.0'?><Property><Mesh file=''>"
        "<Points Count='3'><P x='0' y='0' z='1'/><P x='1' y='0' z='0'/>"
        "<P x='0' y='1' z='0'/></Points>"
        "<Faces Count='1'><F p0='0' p1='1' p2='2' n0='-1' n1='-1' n2='-1'/>"
        "</Faces></Mesh></Property>");
    Base::XMLReader xmlReader("Mesh.xml", xmlInput);
    Mesh::PropertyMeshKernel fromXml;
    fromXml.Restore(xmlReader);
    EXPECT_EQ(fromXml.getValue().getKernel().CountPoints(), 3U);
    EXPECT_EQ(fromXml.getValue().getKernel().CountFacets(), 1U);
}

// NOLINTEND(cppcoreguidelines-*,readability-*)

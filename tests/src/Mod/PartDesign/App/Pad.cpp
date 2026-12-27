// SPDX-License-Identifier: LGPL-2.1-or-later

#include <gtest/gtest.h>
#include "src/App/InitApplication.h"

#include <algorithm>
#include <vector>

#include <App/Application.h>
#include <App/Document.h>
#include <Base/Exception.h>
#include <Mod/Part/App/Datums.h>
#include <Mod/Part/App/Geometry.h>

#include <cmath>
#include <numbers>
#include <string>

#include <BRepGProp.hxx>
#include <GProp_GProps.hxx>

#include <Mod/PartDesign/App/Body.h>
#include <Mod/PartDesign/App/FeaturePad.h>
#include <Mod/PartDesign/App/FeaturePocket.h>
#include <Mod/Sketcher/App/SketchObject.h>

// NOLINTBEGIN(readability-magic-numbers,cppcoreguidelines-avoid-magic-numbers)

namespace
{

double volumeOf(const TopoDS_Shape& shape)
{
    GProp_GProps properties;
    BRepGProp::VolumeProperties(shape, properties);
    return std::abs(properties.Mass());
}

}  // namespace

class PadTest: public ::testing::Test
{
protected:
    static void SetUpTestSuite()
    {
        tests::initApplication();
    }

    void SetUp() override
    {
        _doc = App::GetApplication().newDocument("Pad_test", "testUser");
        _body = _doc->addObject<PartDesign::Body>();
        _sketch = _doc->addObject<Sketcher::SketchObject>("Sketch");
        _body->addObject(_sketch);

        _sketch->AttachmentSupport.setValue(_doc->getObject("XY_Plane"), "");
        _sketch->MapMode.setValue("FlatFace");
        Part::GeomCircle circle;
        circle.setRadius(10.0);
        _sketch->addGeometry(&circle, false);
    }

    void TearDown() override
    {
        App::GetApplication().closeDocument(_doc->getName());
    }

    App::Document* getDocument() const
    {
        return _doc;
    }

    PartDesign::Body* getBody() const
    {
        return _body;
    }

    Sketcher::SketchObject* getSketch() const
    {
        return _sketch;
    }

private:
    App::Document* _doc = nullptr;
    PartDesign::Body* _body = nullptr;
    Sketcher::SketchObject* _sketch = nullptr;
};

TEST_F(PadTest, PocketZeroLengthClearsPreview)
{
    auto doc = getDocument();
    auto body = getBody();
    auto sketch = getSketch();

    doc->recompute();

    auto pad = doc->addObject<PartDesign::Pad>("Pad");
    body->addObject(pad);
    pad->Profile.setValue(sketch, {""});
    pad->Length.setValue(10.0);
    doc->recompute();
    ASSERT_FALSE(pad->isError()) << pad->getStatusString();

    auto pocketSketch = doc->addObject<Sketcher::SketchObject>("PocketSketch");
    body->addObject(pocketSketch);
    pocketSketch->AttachmentSupport.setValue(doc->getObject("XY_Plane"), "");
    pocketSketch->MapMode.setValue("FlatFace");
    Part::GeomCircle pocketCircle;
    pocketCircle.setRadius(5.0);
    pocketSketch->addGeometry(&pocketCircle, false);
    doc->recompute();

    auto pocket = doc->addObject<PartDesign::Pocket>("Pocket");
    body->addObject(pocket);
    pocket->Profile.setValue(pocketSketch, {""});
    pocket->Reversed.setValue(true);
    pocket->Length.setValue(5.0);
    doc->recompute();
    ASSERT_FALSE(pocket->isError()) << pocket->getStatusString();
    EXPECT_GT(volumeOf(pocket->AddSubShape.getShape().getShape()), 0.0);
    EXPECT_LT(volumeOf(pocket->Shape.getValue()), volumeOf(pad->Shape.getValue()));
    pocket->updatePreviewShape();
    EXPECT_GT(volumeOf(pocket->PreviewShape.getShape().getShape()), 0.0);

    pocket->Length.setValue(0.0);
    doc->recompute();
    EXPECT_TRUE(pocket->isError());
    EXPECT_NE(std::string(pocket->getStatusString()).find("zero"), std::string::npos);
    EXPECT_TRUE(pocket->AddSubShape.getShape().isEmpty());
    EXPECT_TRUE(pocket->PreviewShape.getShape().isEmpty());

    pocket->Length.setValue(5.0);
    pocket->SideType.setValue("Symmetric");
    doc->recompute();
    ASSERT_FALSE(pocket->isError()) << pocket->getStatusString();
    EXPECT_GT(volumeOf(pocket->AddSubShape.getShape().getShape()), 0.0);
    pocket->updatePreviewShape();
    EXPECT_GT(volumeOf(pocket->PreviewShape.getShape().getShape()), 0.0);

    pocket->Length.setValue(0.0);
    doc->recompute();
    EXPECT_TRUE(pocket->isError());
    EXPECT_NE(std::string(pocket->getStatusString()).find("zero"), std::string::npos);
    EXPECT_TRUE(pocket->AddSubShape.getShape().isEmpty());
    EXPECT_TRUE(pocket->PreviewShape.getShape().isEmpty());

    pocket->SideType.setValue("Two sides");
    pocket->Type.setValue("ThroughAll");
    pocket->Type2.setValue("Length");
    pocket->Length2.setValue(0.0);
    doc->recompute();
    ASSERT_FALSE(pocket->isError()) << pocket->getStatusString();
    EXPECT_GT(volumeOf(pocket->AddSubShape.getShape().getShape()), 0.0);
    EXPECT_GT(volumeOf(pocket->Shape.getValue()), 0.0);
    EXPECT_LT(volumeOf(pocket->Shape.getValue()), volumeOf(pad->Shape.getValue()));
}

TEST_F(PadTest, PlaneProfileWithoutBaseUsesPlanePlacement)
{
    auto* doc = getDocument();
    auto* plane = doc->addObject<Part::DatumPlane>("Plane");
    getBody()->addObject(plane);
    auto* pad = doc->addObject<PartDesign::Pad>("Pad");
    getBody()->addObject(pad);
    pad->Profile.setValue(plane, {""});

    const Base::Placement initial(Base::Vector3d(2.0, 3.0, 5.0), Base::Rotation());
    plane->Placement.setValue(initial);
    ASSERT_EQ(pad->getVerifiedObject(), static_cast<App::DocumentObject*>(plane));
    EXPECT_EQ(pad->getBaseObject(true), nullptr);
    EXPECT_THROW(static_cast<void>(pad->getBaseObject()), Base::RuntimeError);
    EXPECT_EQ(pad->getSketchAxisCount(), -1);

    pad->positionByPrevious();
    EXPECT_TRUE(pad->Placement.getValue().isSame(initial));

    const Base::Placement move(Base::Vector3d(0.0, 0.0, 4.0), Base::Rotation());
    pad->transformPlacement(move);
    EXPECT_TRUE(plane->Placement.getValue().isSame(move * initial));
    EXPECT_TRUE(pad->Placement.getValue().isSame(plane->Placement.getValue()));
}

TEST_F(PadTest, ProfileValidationAndSketchPlacement)
{
    auto* doc = getDocument();
    auto* pad = doc->addObject<PartDesign::Pad>("Pad");
    auto* invalid = doc->addObject<App::DocumentObject>("InvalidProfile");

    for (auto* profile : {invalid, static_cast<App::DocumentObject*>(nullptr)}) {
        pad->Profile.setValue(profile, {""});
        EXPECT_EQ(pad->getVerifiedObject(true), nullptr);
        EXPECT_THROW(static_cast<void>(pad->getVerifiedObject()), Base::RuntimeError);
        EXPECT_EQ(pad->getBaseObject(true), nullptr);
    }

    auto* feature = doc->addObject<Part::Feature>("FeatureProfile");
    pad->Profile.setValue(feature, {""});
    EXPECT_EQ(pad->getVerifiedObject(), feature);
    EXPECT_EQ(pad->getBaseObject(true), feature);

    auto* sketch = getSketch();
    sketch->AttachmentSupport.setValue(nullptr, "");
    pad->Profile.setValue(sketch, {""});
    EXPECT_EQ(pad->getVerifiedObject(), sketch);
    EXPECT_EQ(pad->getSketchAxisCount(), sketch->getAxisCount());
    const Base::Placement initial = sketch->Placement.getValue();
    const Base::Placement move(Base::Vector3d(0.0, 0.0, 4.0), Base::Rotation());
    pad->transformPlacement(move);
    EXPECT_TRUE(sketch->Placement.getValue().isSame(move * initial));
}

TEST_F(PadTest, OverlappingProfilesPadPreviewUsesUnionVolume)
{
    auto doc = getDocument();
    auto body = getBody();
    auto sketch = getSketch();

    Part::GeomCircle secondCircle;
    secondCircle.setCenter(Base::Vector3d(10.0, 0.0, 0.0));
    secondCircle.setRadius(10.0);
    sketch->addGeometry(&secondCircle, false);
    doc->recompute();

    auto pad = doc->addObject<PartDesign::Pad>("Pad");
    body->addObject(pad);
    pad->Profile.setValue(sketch, {""});
    pad->Length.setValue(10.0);
    doc->recompute();
    ASSERT_FALSE(pad->isError()) << pad->getStatusString();

    pad->updatePreviewShape();

    const double radius = 10.0;
    const double centreDistance = 10.0;
    const double height = 10.0;
    const double lensArea = 2.0 * radius * radius * std::acos(centreDistance / (2.0 * radius))
        - 0.5 * centreDistance * std::sqrt(4.0 * radius * radius - centreDistance * centreDistance);
    const double unionArea = 2.0 * std::numbers::pi * radius * radius - lensArea;
    const double unionVolume = unionArea * height;
    const double sumVolume = 2.0 * std::numbers::pi * radius * radius * height;

    const double toolVolume = volumeOf(pad->AddSubShape.getShape().getShape());
    const double previewVolume = volumeOf(pad->PreviewShape.getShape().getShape());
    const double finalVolume = volumeOf(pad->Shape.getValue());

    EXPECT_NEAR(toolVolume, unionVolume, 1e-3);
    EXPECT_NEAR(previewVolume, unionVolume, 1e-3);
    EXPECT_NEAR(finalVolume, unionVolume, 1e-3);
    EXPECT_LT(toolVolume, sumVolume);
}

TEST_F(PadTest, TestMidPlaneTwoLength)
{
    auto doc = getDocument();
    auto body = getBody();
    auto sketch = getSketch();

    doc->recompute();

    auto pad = doc->addObject<PartDesign::Pad>("Pad");
    body->addObject(pad);
    pad->Profile.setValue(sketch, {""});
    pad->Direction.setValue(0.0, 0.0, 1.0);
    pad->Midplane.setValue(true);
    pad->Length.setValue(10.0);
    pad->Length2.setValue(20.0);

    pad->SideType.setValue("Two sides");

    doc->recompute();

    auto bbox = pad->Shape.getBoundingBox();

    EXPECT_DOUBLE_EQ(bbox.MaxX, 10.0);
    EXPECT_DOUBLE_EQ(bbox.MinX, -10.0);
    EXPECT_DOUBLE_EQ(bbox.MaxY, 10.0);
    EXPECT_DOUBLE_EQ(bbox.MinY, -10.0);
    EXPECT_DOUBLE_EQ(bbox.MaxZ, 10.0);
    EXPECT_DOUBLE_EQ(bbox.MinZ, -20.0);
}

TEST_F(PadTest, BaseFeatureMovesFeatureAfterBase)
{
    auto doc = getDocument();
    auto body = getBody();
    auto sketch = getSketch();

    auto a = doc->addObject<PartDesign::Pad>("A");
    auto b = doc->addObject<PartDesign::Pad>("B");
    auto c = doc->addObject<PartDesign::Pad>("C");
    body->addObject(a);
    body->addObject(b);
    body->addObject(c);

    ASSERT_EQ(body->Tip.getValue(), c);
    ASSERT_EQ(b->BaseFeature.getValue(), a);
    ASSERT_EQ(c->BaseFeature.getValue(), b);
    ASSERT_EQ(body->Group.getValues(), (std::vector<App::DocumentObject*> {sketch, a, b, c}));

    c->BaseFeature.setValue(a);

    const std::vector<App::DocumentObject*> expected {sketch, a, c, b};
    const auto group = body->Group.getValues();
    EXPECT_EQ(group, expected);
    EXPECT_EQ(std::count(group.begin(), group.end(), c), 1);
    auto aIt = std::find(group.begin(), group.end(), a);
    ASSERT_NE(aIt, group.end());
    ASSERT_NE(std::next(aIt), group.end());
    EXPECT_EQ(*std::next(aIt), c);

    EXPECT_EQ(c->BaseFeature.getValue(), a);
    EXPECT_EQ(b->BaseFeature.getValue(), a);
    EXPECT_EQ(a->BaseFeature.getValue(), nullptr);
    EXPECT_EQ(body->Tip.getValue(), c);

    int groupChanges = 0;
    const fastsignals::scoped_connection connection = body->Group.signalChanged.connect(
        [&groupChanges](const App::Property&) { ++groupChanges; }
    );
    c->BaseFeature.setValue(a);
    EXPECT_EQ(groupChanges, 0);
    EXPECT_EQ(body->Group.getValues(), expected);
    EXPECT_EQ(body->Tip.getValue(), c);
    EXPECT_EQ(b->BaseFeature.getValue(), a);
}

TEST_F(PadTest, BaseFeaturePreservesInterveningSketch)
{
    auto* doc = getDocument();
    auto* body = getBody();
    auto* pad = doc->addObject<PartDesign::Pad>("Pad");
    body->addObject(pad);

    auto* sketch = doc->addObject<Sketcher::SketchObject>("Sketch001");
    body->addObject(sketch);
    auto* pocket = doc->addObject<PartDesign::Pocket>("Pocket");
    pocket->Profile.setValue(sketch, {""});
    body->addObject(pocket);

    EXPECT_EQ(pocket->BaseFeature.getValue(), pad);
    EXPECT_EQ(pocket->Profile.getValue(), sketch);
    EXPECT_EQ(
        body->Group.getValues(),
        (std::vector<App::DocumentObject*> {getSketch(), pad, sketch, pocket})
    );
}

TEST_F(PadTest, BaseFeatureRemovalPreservesInterveningSketch)
{
    auto* doc = getDocument();
    auto* body = getBody();
    auto* a = doc->addObject<PartDesign::Pad>("A");
    auto* b = doc->addObject<PartDesign::Pad>("B");
    body->addObject(a);
    body->addObject(b);
    auto* sketch = doc->addObject<Sketcher::SketchObject>("Sketch001");
    body->addObject(sketch);
    auto* c = doc->addObject<PartDesign::Pocket>("C");
    c->Profile.setValue(sketch, {""});
    body->addObject(c);

    ASSERT_EQ(c->BaseFeature.getValue(), b);
    ASSERT_EQ(
        body->Group.getValues(),
        (std::vector<App::DocumentObject*> {getSketch(), a, b, sketch, c})
    );
    ASSERT_EQ(body->Tip.getValue(), c);

    body->removeObject(b);

    EXPECT_EQ(c->BaseFeature.getValue(), a);
    EXPECT_EQ(c->Profile.getValue(), sketch);
    EXPECT_EQ(body->Tip.getValue(), c);
    EXPECT_EQ(body->Group.getValues(), (std::vector<App::DocumentObject*> {getSketch(), a, sketch, c}));
}

// NOLINTEND(readability-magic-numbers,cppcoreguidelines-avoid-magic-numbers)

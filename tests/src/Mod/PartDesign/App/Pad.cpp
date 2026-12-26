// SPDX-License-Identifier: LGPL-2.1-or-later

#include <gtest/gtest.h>
#include "src/App/InitApplication.h"

#include <algorithm>
#include <vector>

#include <App/Application.h>
#include <App/Document.h>
#include <Mod/Part/App/Geometry.h>
#include <Mod/PartDesign/App/Body.h>
#include <Mod/PartDesign/App/FeaturePad.h>
#include <Mod/PartDesign/App/FeaturePocket.h>
#include <Mod/Sketcher/App/SketchObject.h>

// NOLINTBEGIN(readability-magic-numbers,cppcoreguidelines-avoid-magic-numbers)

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

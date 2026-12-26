// SPDX-License-Identifier: LGPL-2.1-or-later

#include <gtest/gtest.h>

#include <cmath>
#include <vector>

#include <BRep_Tool.hxx>
#include <BRepBuilderAPI_MakeEdge.hxx>
#include <BRepBuilderAPI_NurbsConvert.hxx>
#include <Geom_BSplineCurve.hxx>
#include <Geom_BSplineSurface.hxx>
#include <Geom_Circle.hxx>
#include <Geom_RectangularTrimmedSurface.hxx>
#include <gp_Ax2.hxx>
#include <gp_Dir.hxx>
#include <gp_Pnt.hxx>
#include <gp_Trsf.hxx>
#include <TopAbs_ShapeEnum.hxx>
#include <TopExp_Explorer.hxx>
#include <TopoDS.hxx>
#include <TopoDS_Edge.hxx>
#include <TopLoc_Location.hxx>

#include "src/App/InitApplication.h"

#include <App/Application.h>
#include <App/Document.h>
#include <App/Origin.h>
#include <Mod/Part/App/Geometry.h>
#include <Mod/PartDesign/App/Body.h>
#include <Mod/PartDesign/App/FeatureLinearPattern.h>
#include <Mod/PartDesign/App/FeatureLoft.h>
#include <Mod/PartDesign/App/FeatureMultiTransform.h>
#include <Mod/PartDesign/App/FeaturePad.h>
#include <Mod/PartDesign/App/FeatureScaled.h>
#include <Mod/Sketcher/App/SketchObject.h>

// NOLINTBEGIN(readability-magic-numbers,cppcoreguidelines-avoid-magic-numbers)

namespace
{

constexpr double cylinderRadius = 10.0;
constexpr double cylinderHeight = 20.0;
constexpr double cylinderCenterX = 3.0;
constexpr double cylinderCenterY = -4.0;
constexpr double positionTolerance = 1.0e-6;

bool hasRationalBSplineFace(const TopoDS_Shape& shape)
{
    for (TopExp_Explorer it(shape, TopAbs_FACE); it.More(); it.Next()) {
        TopLoc_Location location;
        Handle(Geom_Surface) surface = BRep_Tool::Surface(TopoDS::Face(it.Current()), location);
        while (Handle(Geom_RectangularTrimmedSurface) trimmed
               = Handle(Geom_RectangularTrimmedSurface)::DownCast(surface)) {
            surface = trimmed->BasisSurface();
        }
        const Handle(Geom_BSplineSurface) spline = Handle(Geom_BSplineSurface)::DownCast(surface);
        if (!spline.IsNull() && (spline->IsURational() || spline->IsVRational())) {
            return true;
        }
    }
    return false;
}

Handle(Geom_BSplineCurve) makeRationalCircleCurve(double cx, double cy, double radius)
{
    const gp_Ax2 axis(gp_Pnt(cx, cy, 0.0), gp_Dir(0.0, 0.0, 1.0));
    const Handle(Geom_Circle) circle = new Geom_Circle(axis, radius);
    const TopoDS_Edge edge = BRepBuilderAPI_MakeEdge(circle).Edge();
    const TopoDS_Shape converted = BRepBuilderAPI_NurbsConvert(edge).Shape();
    TopExp_Explorer it(converted, TopAbs_EDGE);
    if (!it.More()) {
        return {};
    }
    Standard_Real first = 0.0;
    Standard_Real last = 0.0;
    Handle(Geom_Curve) curve = BRep_Tool::Curve(TopoDS::Edge(it.Current()), first, last);
    return Handle(Geom_BSplineCurve)::DownCast(curve);
}

void expectTransformsClose(const gp_Trsf& actual, const gp_Trsf& expected)
{
    EXPECT_NEAR(actual.ScaleFactor(), expected.ScaleFactor(), positionTolerance);
    for (int row = 1; row <= 3; ++row) {
        for (int col = 1; col <= 4; ++col) {
            EXPECT_NEAR(actual.Value(row, col), expected.Value(row, col), positionTolerance);
        }
    }
}

void expectVectorsClose(const Base::Vector3d& actual, const Base::Vector3d& expected)
{
    EXPECT_NEAR(actual.x, expected.x, positionTolerance);
    EXPECT_NEAR(actual.y, expected.y, positionTolerance);
    EXPECT_NEAR(actual.z, expected.z, positionTolerance);
}

}  // namespace

class ScaledRationalBSplineTest: public ::testing::Test
{
protected:
    static void SetUpTestSuite()
    {
        tests::initApplication();
    }

    void SetUp() override
    {
        _docName = App::GetApplication().getUniqueDocumentName("ScaledRationalBSpline");
        _doc = App::GetApplication().newDocument(_docName.c_str(), "testUser");
    }

    void TearDown() override
    {
        App::GetApplication().closeDocument(_docName.c_str());
    }

    Sketcher::SketchObject* addCircleSectionSketch(
        PartDesign::Body* body,
        double zOffset,
        bool rational
    ) const
    {
        auto* sketch = _doc->addObject<Sketcher::SketchObject>("SectionSketch");
        body->addObject(sketch);
        sketch->AttachmentSupport.setValue(body->getOrigin()->getXY(), "");
        sketch->MapMode.setValue("FlatFace");
        sketch->AttachmentOffset.setValue(
            Base::Placement(Base::Vector3d(0.0, 0.0, zOffset), Base::Rotation())
        );

        if (rational) {
            const Handle(Geom_BSplineCurve) nurbs
                = makeRationalCircleCurve(cylinderCenterX, cylinderCenterY, cylinderRadius);
            EXPECT_FALSE(nurbs.IsNull());
            EXPECT_TRUE(nurbs->IsRational());
            Part::GeomBSplineCurve curve(nurbs);
            sketch->addGeometry(&curve, false);
        }
        else {
            Part::GeomCircle circle;
            circle.setCenter(Base::Vector3d(cylinderCenterX, cylinderCenterY, 0.0));
            circle.setRadius(cylinderRadius);
            sketch->addGeometry(&circle, false);
        }
        return sketch;
    }

    PartDesign::Pad* addBasePad(PartDesign::Body* body) const
    {
        auto* sketch = _doc->addObject<Sketcher::SketchObject>("BaseSketch");
        body->addObject(sketch);
        sketch->AttachmentSupport.setValue(body->getOrigin()->getXY(), "");
        sketch->MapMode.setValue("FlatFace");

        const Base::Vector3d p0(-40.0, -40.0, 0.0);
        const Base::Vector3d p1(140.0, -40.0, 0.0);
        const Base::Vector3d p2(140.0, 40.0, 0.0);
        const Base::Vector3d p3(-40.0, 40.0, 0.0);
        Part::GeomLineSegment l0;
        l0.setPoints(p0, p1);
        Part::GeomLineSegment l1;
        l1.setPoints(p1, p2);
        Part::GeomLineSegment l2;
        l2.setPoints(p2, p3);
        Part::GeomLineSegment l3;
        l3.setPoints(p3, p0);
        sketch->addGeometry(&l0, false);
        sketch->addGeometry(&l1, false);
        sketch->addGeometry(&l2, false);
        sketch->addGeometry(&l3, false);

        auto* pad = _doc->addObject<PartDesign::Pad>("BasePad");
        body->addObject(pad);
        pad->Profile.setValue(sketch, {""});
        pad->Length.setValue(cylinderHeight);
        return pad;
    }

    PartDesign::Loft* addCylinderLoft(
        PartDesign::Body* body,
        double z0,
        double z1,
        bool subtractive,
        bool rational
    ) const
    {
        auto* bottom = addCircleSectionSketch(body, z0, rational);
        auto* top = addCircleSectionSketch(body, z1, rational);
        PartDesign::Loft* loft = subtractive
            ? static_cast<PartDesign::Loft*>(
                  _doc->addObject<PartDesign::SubtractiveLoft>("SubtractiveLoft")
              )
            : static_cast<PartDesign::Loft*>(
                  _doc->addObject<PartDesign::AdditiveLoft>("AdditiveLoft")
              );
        body->addObject(loft);
        loft->Profile.setValue(bottom, {""});
        loft->Sections.setValue(top, {""});
        return loft;
    }

    App::Document* document() const
    {
        return _doc;
    }

private:
    std::string _docName;
    App::Document* _doc = nullptr;
};

TEST_F(ScaledRationalBSplineTest, AdditiveScaledMatchesAnalytic)
{
    auto* analyticBody = document()->addObject<PartDesign::Body>("AnalyticBody");
    auto* rationalBody = document()->addObject<PartDesign::Body>("RationalBody");

    auto* analyticLoft = addCylinderLoft(analyticBody, 0.0, cylinderHeight, false, false);
    auto* rationalLoft = addCylinderLoft(rationalBody, 0.0, cylinderHeight, false, true);

    auto* analyticScaled = document()->addObject<PartDesign::Scaled>("AnalyticScaled");
    analyticBody->addObject(analyticScaled);
    analyticScaled->Originals.setValues({analyticLoft});
    analyticScaled->Factor.setValue(2.0);
    analyticScaled->Occurrences.setValue(2);

    auto* rationalScaled = document()->addObject<PartDesign::Scaled>("RationalScaled");
    rationalBody->addObject(rationalScaled);
    rationalScaled->Originals.setValues({rationalLoft});
    rationalScaled->Factor.setValue(2.0);
    rationalScaled->Occurrences.setValue(2);

    document()->recompute();

    ASSERT_FALSE(hasRationalBSplineFace(analyticLoft->AddSubShape.getShape().getShape()));
    ASSERT_TRUE(hasRationalBSplineFace(rationalLoft->AddSubShape.getShape().getShape()));

    const auto analyticTrsfs = analyticScaled->getTransformations({analyticLoft});
    const auto rationalTrsfs = rationalScaled->getTransformations({rationalLoft});
    ASSERT_EQ(analyticTrsfs.size(), 2U);
    ASSERT_EQ(rationalTrsfs.size(), 2U);
    expectTransformsClose(rationalTrsfs.back(), analyticTrsfs.back());

    Base::Vector3d analyticCenter;
    Base::Vector3d rationalCenter;
    ASSERT_TRUE(analyticScaled->Shape.getShape().getCenterOfGravity(analyticCenter));
    ASSERT_TRUE(rationalScaled->Shape.getShape().getCenterOfGravity(rationalCenter));
    expectVectorsClose(rationalCenter, analyticCenter);
}

TEST_F(ScaledRationalBSplineTest, SubtractiveScaledMatchesAnalytic)
{
    auto* analyticBody = document()->addObject<PartDesign::Body>("AnalyticBody");
    auto* rationalBody = document()->addObject<PartDesign::Body>("RationalBody");
    addBasePad(analyticBody);
    addBasePad(rationalBody);

    auto* analyticLoft = addCylinderLoft(analyticBody, 0.0, cylinderHeight, true, false);
    auto* rationalLoft = addCylinderLoft(rationalBody, 0.0, cylinderHeight, true, true);

    auto* analyticScaled = document()->addObject<PartDesign::Scaled>("AnalyticScaled");
    analyticBody->addObject(analyticScaled);
    analyticScaled->Originals.setValues({analyticLoft});
    analyticScaled->Factor.setValue(1.5);
    analyticScaled->Occurrences.setValue(2);

    auto* rationalScaled = document()->addObject<PartDesign::Scaled>("RationalScaled");
    rationalBody->addObject(rationalScaled);
    rationalScaled->Originals.setValues({rationalLoft});
    rationalScaled->Factor.setValue(1.5);
    rationalScaled->Occurrences.setValue(2);

    document()->recompute();

    ASSERT_FALSE(hasRationalBSplineFace(analyticLoft->AddSubShape.getShape().getShape()));
    ASSERT_TRUE(hasRationalBSplineFace(rationalLoft->AddSubShape.getShape().getShape()));

    const auto analyticTrsfs = analyticScaled->getTransformations({analyticLoft});
    const auto rationalTrsfs = rationalScaled->getTransformations({rationalLoft});
    ASSERT_EQ(analyticTrsfs.size(), 2U);
    ASSERT_EQ(rationalTrsfs.size(), 2U);
    expectTransformsClose(rationalTrsfs.back(), analyticTrsfs.back());

    Base::Vector3d analyticCenter;
    Base::Vector3d rationalCenter;
    ASSERT_TRUE(analyticScaled->Shape.getShape().getCenterOfGravity(analyticCenter));
    ASSERT_TRUE(rationalScaled->Shape.getShape().getCenterOfGravity(rationalCenter));
    expectVectorsClose(rationalCenter, analyticCenter);
}

TEST_F(ScaledRationalBSplineTest, AdditiveMultiTransformScaledMatchesAnalytic)
{
    auto* analyticBody = document()->addObject<PartDesign::Body>("AnalyticBody");
    auto* rationalBody = document()->addObject<PartDesign::Body>("RationalBody");
    addBasePad(analyticBody);
    addBasePad(rationalBody);

    auto* analyticLoft
        = addCylinderLoft(analyticBody, cylinderHeight, 2.0 * cylinderHeight, false, false);
    auto* rationalLoft
        = addCylinderLoft(rationalBody, cylinderHeight, 2.0 * cylinderHeight, false, true);

    auto addMultiTransform = [&](PartDesign::Body* body, PartDesign::Loft* original) {
        auto* mt = document()->addObject<PartDesign::MultiTransform>("MultiTransform");
        body->addObject(mt);
        mt->Originals.setValues({original});

        auto* pattern = document()->addObject<PartDesign::LinearPattern>("LinearPattern");
        body->addObject(pattern);
        pattern->Direction.setValue(body->getOrigin()->getX(), {""});
        pattern->Length.setValue(50.0);
        pattern->Occurrences.setValue(2);

        auto* scaled = document()->addObject<PartDesign::Scaled>("Scaled");
        body->addObject(scaled);
        scaled->Factor.setValue(2.0);
        scaled->Occurrences.setValue(2);

        mt->Transformations.setValues({pattern, scaled});
        return mt;
    };

    auto* analyticMt = addMultiTransform(analyticBody, analyticLoft);
    auto* rationalMt = addMultiTransform(rationalBody, rationalLoft);

    document()->recompute();

    ASSERT_FALSE(hasRationalBSplineFace(analyticLoft->AddSubShape.getShape().getShape()));
    ASSERT_TRUE(hasRationalBSplineFace(rationalLoft->AddSubShape.getShape().getShape()));

    const auto analyticTrsfs = analyticMt->getTransformations({analyticLoft});
    const auto rationalTrsfs = rationalMt->getTransformations({rationalLoft});
    ASSERT_EQ(analyticTrsfs.size(), 2U);
    ASSERT_EQ(rationalTrsfs.size(), 2U);
    expectTransformsClose(rationalTrsfs.back(), analyticTrsfs.back());

    Base::Vector3d analyticCenter;
    Base::Vector3d rationalCenter;
    ASSERT_TRUE(analyticMt->Shape.getShape().getCenterOfGravity(analyticCenter));
    ASSERT_TRUE(rationalMt->Shape.getShape().getCenterOfGravity(rationalCenter));
    expectVectorsClose(rationalCenter, analyticCenter);
}

TEST_F(ScaledRationalBSplineTest, SubtractiveMultiTransformScaledMatchesAnalytic)
{
    auto* analyticBody = document()->addObject<PartDesign::Body>("AnalyticBody");
    auto* rationalBody = document()->addObject<PartDesign::Body>("RationalBody");
    addBasePad(analyticBody);
    addBasePad(rationalBody);

    auto* analyticLoft = addCylinderLoft(analyticBody, 0.0, cylinderHeight, true, false);
    auto* rationalLoft = addCylinderLoft(rationalBody, 0.0, cylinderHeight, true, true);

    auto addMultiTransform = [&](PartDesign::Body* body, PartDesign::Loft* original) {
        auto* mt = document()->addObject<PartDesign::MultiTransform>("MultiTransform");
        body->addObject(mt);
        mt->Originals.setValues({original});

        auto* pattern = document()->addObject<PartDesign::LinearPattern>("LinearPattern");
        body->addObject(pattern);
        pattern->Direction.setValue(body->getOrigin()->getX(), {""});
        pattern->Length.setValue(50.0);
        pattern->Occurrences.setValue(2);

        auto* scaled = document()->addObject<PartDesign::Scaled>("Scaled");
        body->addObject(scaled);
        scaled->Factor.setValue(1.5);
        scaled->Occurrences.setValue(2);

        mt->Transformations.setValues({pattern, scaled});
        return mt;
    };

    auto* analyticMt = addMultiTransform(analyticBody, analyticLoft);
    auto* rationalMt = addMultiTransform(rationalBody, rationalLoft);

    document()->recompute();

    ASSERT_FALSE(hasRationalBSplineFace(analyticLoft->AddSubShape.getShape().getShape()));
    ASSERT_TRUE(hasRationalBSplineFace(rationalLoft->AddSubShape.getShape().getShape()));

    const auto analyticTrsfs = analyticMt->getTransformations({analyticLoft});
    const auto rationalTrsfs = rationalMt->getTransformations({rationalLoft});
    ASSERT_EQ(analyticTrsfs.size(), 2U);
    ASSERT_EQ(rationalTrsfs.size(), 2U);
    expectTransformsClose(rationalTrsfs.back(), analyticTrsfs.back());

    Base::Vector3d analyticCenter;
    Base::Vector3d rationalCenter;
    ASSERT_TRUE(analyticMt->Shape.getShape().getCenterOfGravity(analyticCenter));
    ASSERT_TRUE(rationalMt->Shape.getShape().getCenterOfGravity(rationalCenter));
    expectVectorsClose(rationalCenter, analyticCenter);
}

// NOLINTEND(readability-magic-numbers,cppcoreguidelines-avoid-magic-numbers)

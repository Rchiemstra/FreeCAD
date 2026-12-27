// SPDX-License-Identifier: LGPL-2.1-or-later

#include <FCConfig.h>

#include <BRepBuilderAPI_MakeEdge.hxx>

#include <cstdlib>
#include <memory>
#include <utility>

#include <App/Application.h>
#include <App/Document.h>
#include <App/Expression.h>
#include <App/Link.h>
#include <App/ObjectIdentifier.h>
#include <Base/Interpreter.h>
#include <Base/Exception.h>
#include <Base/PyObjectBase.h>
#include <Mod/Part/App/DatumFeature.h>
#include <Mod/Sketcher/App/GeoEnum.h>
#include <Mod/Sketcher/App/GeoList.h>
#include <Mod/Sketcher/App/ExternalGeometryFacade.h>
#include <Mod/Sketcher/App/SketchObject.h>
#include "SketcherTestHelpers.h"
#include <Mod/Sketcher/Gui/SketcherPresentationInputs.h>

using namespace SketcherTestHelpers;


TEST_F(SketchObjectTest, createSketchObject)  // NOLINT
{
    // Arrange

    // Act

    // Assert
}

namespace
{
class TestDatum: public Part::Datum
{
public:
    const char* getViewProviderName() const override
    {
        return "";
    }
};
}

TEST_F(SketchObjectTest, testValidateExternalLink)
{
    auto* sketch = getObject();
    auto* doc = sketch->getDocument();
    auto* source = doc->addObject<Sketcher::SketchObject>("Source");
    Part::GeomLineSegment line;
    line.setPoints(Base::Vector3d(1, 2, 0), Base::Vector3d(4, 2, 0));
    source->addGeometry(&line);
    doc->recompute();
    auto* link = doc->addObject<App::Link>("SourceLink");
    link->LinkedObject.setValue(source);
    doc->recompute();
    auto* feature = doc->addObject<Part::Feature>("Feature");
    const TopoDS_Shape edge = BRepBuilderAPI_MakeEdge(gp_Pnt(0, 0, 0), gp_Pnt(2, 0, 0));
    feature->Shape.setValue(edge);
    auto* datum = new TestDatum;
    ASSERT_TRUE(doc->addObject(datum, "Datum"));
    datum->Shape.setValue(edge);
    sketch->ExternalGeometry.setValues(
        {link, feature, datum, feature}, {"Edge1", "Edge1", "Edge1", "Edge99"}
    );

    sketch->validateExternalLinks();

    const auto objects = sketch->ExternalGeometry.getValues();
    ASSERT_EQ(objects.size(), 3U);
    EXPECT_EQ(objects[0], link);
    EXPECT_EQ(objects[1], feature);
    EXPECT_EQ(objects[2], datum);
}

TEST_F(SketchObjectTest, testGeoIdFromShapeTypeEdge)
{
    // Arrange
    // TODO: Do we need to separate existing vs non-existing?
    // It would need to be implemented in code as well.
    Data::IndexedName name("Edge", 1);
    int geoId;
    Sketcher::PointPos posId;

    // Act
    getObject()->geoIdFromShapeType(name, geoId, posId);

    // Assert
    EXPECT_EQ(geoId, 0);
    EXPECT_EQ(posId, Sketcher::PointPos::none);
}

TEST_F(SketchObjectTest, testGeoIdFromShapeTypeVertex)
{
    // Arrange
    // For operating on vertices, there is newName a check if the vertex exists.
    Base::Vector3d p1(0.0, 0.0, 0.0), p2(1.0, 0.0, 0.0);
    std::unique_ptr<Part::Geometry> geoline(new Part::GeomLineSegment());
    static_cast<Part::GeomLineSegment*>(geoline.get())->setPoints(p1, p2);
    getObject()->addGeometry(geoline.get());
    // TODO: Do we need to separate existing vs non-existing?
    // It would need to be implemented in code as well.
    Data::IndexedName name("Vertex", 1);
    int geoId;
    Sketcher::PointPos posId;

    // Act
    getObject()->geoIdFromShapeType(name, geoId, posId);

    // Assert
    EXPECT_EQ(geoId, 0);
    EXPECT_EQ(posId, Sketcher::PointPos::start);
}

TEST_F(SketchObjectTest, testGeoIdFromShapeTypeExternalEdge)
{
    // Arrange
    // TODO: Do we need to separate existing vs non-existing?
    // It would need to be implemented in code as well.
    Data::IndexedName name("ExternalEdge", 1);
    int geoId;
    Sketcher::PointPos posId;

    // Act
    getObject()->geoIdFromShapeType(name, geoId, posId);

    // Assert
    EXPECT_EQ(geoId, Sketcher::GeoEnum::RefExt);
    EXPECT_EQ(posId, Sketcher::PointPos::none);
}

TEST_F(SketchObjectTest, testGeoIdFromShapeTypeHAxis)
{
    // Arrange
    Data::IndexedName name("H_Axis");
    int geoId;
    Sketcher::PointPos posId;

    // Act
    getObject()->geoIdFromShapeType(name, geoId, posId);

    // Assert
    EXPECT_EQ(geoId, Sketcher::GeoEnum::HAxis);
    EXPECT_EQ(posId, Sketcher::PointPos::none);
}

TEST_F(SketchObjectTest, testGeoIdFromShapeTypeVAxis)
{
    // Arrange
    Data::IndexedName name("V_Axis");
    int geoId;
    Sketcher::PointPos posId;

    // Act
    getObject()->geoIdFromShapeType(name, geoId, posId);

    // Assert
    EXPECT_EQ(geoId, Sketcher::GeoEnum::VAxis);
    EXPECT_EQ(posId, Sketcher::PointPos::none);
}

TEST_F(SketchObjectTest, testGeoIdFromShapeTypeRootPoint)
{
    // Arrange
    Data::IndexedName name("RootPoint");
    int geoId;
    Sketcher::PointPos posId;

    // Act
    getObject()->geoIdFromShapeType(name, geoId, posId);

    // Assert
    EXPECT_EQ(geoId, Sketcher::GeoEnum::RtPnt);
    EXPECT_EQ(posId, Sketcher::PointPos::start);
}

TEST_F(SketchObjectTest, testGetPointFromGeomPoint)
{
    // Arrange
    Base::Vector3d coords(1.0, 2.0, 0.0);
    Part::GeomPoint point(coords);

    // Act
    auto ptStart = Sketcher::SketchObject::getPoint(&point, Sketcher::PointPos::start);
    auto ptMid = Sketcher::SketchObject::getPoint(&point, Sketcher::PointPos::mid);
    auto ptEnd = Sketcher::SketchObject::getPoint(&point, Sketcher::PointPos::end);
    // TODO: Maybe we want this to give an error instead of some default value
    [[maybe_unused]] auto ptNone = Sketcher::SketchObject::getPoint(&point, Sketcher::PointPos::none);

    // Assert
    EXPECT_DOUBLE_EQ(ptStart[0], 1.0);
    EXPECT_DOUBLE_EQ(ptStart[1], 2.0);
    EXPECT_DOUBLE_EQ(ptMid[0], 1.0);
    EXPECT_DOUBLE_EQ(ptMid[1], 2.0);
    EXPECT_DOUBLE_EQ(ptEnd[0], 1.0);
    EXPECT_DOUBLE_EQ(ptEnd[1], 2.0);
}

TEST_F(SketchObjectTest, testGetPointFromGeomLineSegment)
{
    // Arrange
    Base::Vector3d coords1(1.0, 2.0, 0.0);
    Base::Vector3d coords2(3.0, 4.0, 0.0);
    Part::GeomLineSegment lineSeg;
    lineSeg.setPoints(coords1, coords2);

    // Act
    auto ptStart = Sketcher::SketchObject::getPoint(&lineSeg, Sketcher::PointPos::start);
    // TODO: Maybe we want this to give an error instead of some default value
    [[maybe_unused]] auto ptMid = Sketcher::SketchObject::getPoint(&lineSeg, Sketcher::PointPos::mid);
    auto ptEnd = Sketcher::SketchObject::getPoint(&lineSeg, Sketcher::PointPos::end);
    // TODO: Maybe we want this to give an error instead of some default value
    [[maybe_unused]] auto ptNone = Sketcher::SketchObject::getPoint(&lineSeg, Sketcher::PointPos::none);

    // Assert
    EXPECT_DOUBLE_EQ(ptStart[0], 1.0);
    EXPECT_DOUBLE_EQ(ptStart[1], 2.0);
    EXPECT_DOUBLE_EQ(ptEnd[0], 3.0);
    EXPECT_DOUBLE_EQ(ptEnd[1], 4.0);
}

TEST_F(SketchObjectTest, testGetPointFromGeomCircle)
{
    // Arrange
    Base::Vector3d coordsCenter(1.0, 2.0, 0.0);
    double radius = 3.0;
    Part::GeomCircle circle;
    circle.setCenter(coordsCenter);
    circle.setRadius(radius);

    // Act
    // TODO: Maybe we want this to give an error instead of some default value
    auto ptStart = Sketcher::SketchObject::getPoint(&circle, Sketcher::PointPos::start);
    auto ptMid = Sketcher::SketchObject::getPoint(&circle, Sketcher::PointPos::mid);
    // TODO: Maybe we want this to give an error instead of some default value
    auto ptEnd = Sketcher::SketchObject::getPoint(&circle, Sketcher::PointPos::end);
    // TODO: Maybe we want this to give an error instead of some default value
    [[maybe_unused]] auto ptNone = Sketcher::SketchObject::getPoint(&circle, Sketcher::PointPos::none);

    // Assert
    // NOTE: Presently, start/end points of a circle are defined as the point on circle right of the
    // the center
    EXPECT_DOUBLE_EQ(ptStart[0], 1.0 + radius);
    EXPECT_DOUBLE_EQ(ptStart[1], 2.0);
    EXPECT_DOUBLE_EQ(ptEnd[0], 1.0 + radius);
    EXPECT_DOUBLE_EQ(ptEnd[1], 2.0);
    EXPECT_DOUBLE_EQ(ptMid[0], 1.0);
    EXPECT_DOUBLE_EQ(ptMid[1], 2.0);
}

TEST_F(SketchObjectTest, testGetPointFromGeomEllipse)
{
    // Arrange
    Base::Vector3d coordsCenter(1.0, 2.0, 0.0);
    double majorRadius = 4.0;
    double minorRadius = 3.0;
    Part::GeomEllipse ellipse;
    ellipse.setCenter(coordsCenter);
    ellipse.setMajorRadius(majorRadius);
    ellipse.setMinorRadius(minorRadius);

    // Act
    // TODO: Maybe we want this to give an error instead of some default value
    auto ptStart = Sketcher::SketchObject::getPoint(&ellipse, Sketcher::PointPos::start);
    auto ptMid = Sketcher::SketchObject::getPoint(&ellipse, Sketcher::PointPos::mid);
    // TODO: Maybe we want this to give an error instead of some default value
    auto ptEnd = Sketcher::SketchObject::getPoint(&ellipse, Sketcher::PointPos::end);
    // TODO: Maybe we want this to give an error instead of some default value
    [[maybe_unused]] auto ptNone = Sketcher::SketchObject::getPoint(&ellipse, Sketcher::PointPos::none);

    // Assert
    // NOTE: Presently, start/end points of an ellipse are defined as the point on the major axis in
    // it's "positive" direction
    EXPECT_DOUBLE_EQ(ptStart[0], 1.0 + majorRadius);
    EXPECT_DOUBLE_EQ(ptStart[1], 2.0);
    EXPECT_DOUBLE_EQ(ptEnd[0], 1.0 + majorRadius);
    EXPECT_DOUBLE_EQ(ptEnd[1], 2.0);
    EXPECT_DOUBLE_EQ(ptMid[0], 1.0);
    EXPECT_DOUBLE_EQ(ptMid[1], 2.0);
}

TEST_F(SketchObjectTest, testGetPointFromGeomArcOfCircle)
{
    // Arrange
    Base::Vector3d coordsCenter(1.0, 2.0, 0.0);
    double radius = 3.0, startParam = std::numbers::pi / 3, endParam = std::numbers::pi * 1.5;
    Part::GeomArcOfCircle arcOfCircle;
    arcOfCircle.setCenter(coordsCenter);
    arcOfCircle.setRadius(radius);
    arcOfCircle.setRange(startParam, endParam, true);

    // Act
    auto ptStart = Sketcher::SketchObject::getPoint(&arcOfCircle, Sketcher::PointPos::start);
    auto ptMid = Sketcher::SketchObject::getPoint(&arcOfCircle, Sketcher::PointPos::mid);
    auto ptEnd = Sketcher::SketchObject::getPoint(&arcOfCircle, Sketcher::PointPos::end);
    // TODO: Maybe we want this to give an error instead of some default value
    [[maybe_unused]] auto ptNone
        = Sketcher::SketchObject::getPoint(&arcOfCircle, Sketcher::PointPos::none);

    // Assert
    // NOTE: parameters for arc of circle are CCW angles from positive x-axis
    EXPECT_DOUBLE_EQ(ptStart[0], 1.0 + cos(startParam) * radius);
    EXPECT_DOUBLE_EQ(ptStart[1], 2.0 + sin(startParam) * radius);
    EXPECT_DOUBLE_EQ(ptEnd[0], 1.0 + cos(endParam) * radius);
    EXPECT_DOUBLE_EQ(ptEnd[1], 2.0 + sin(endParam) * radius);
    EXPECT_DOUBLE_EQ(ptMid[0], 1.0);
    EXPECT_DOUBLE_EQ(ptMid[1], 2.0);
}

TEST_F(SketchObjectTest, testGetPointFromGeomArcOfEllipse)
{
    // Arrange
    Base::Vector3d coordsCenter(1.0, 2.0, 0.0);
    double majorRadius = 4.0;
    double minorRadius = 3.0;
    double startParam = std::numbers::pi / 3, endParam = std::numbers::pi * 1.5;
    Part::GeomArcOfEllipse arcOfEllipse;
    arcOfEllipse.setCenter(coordsCenter);
    arcOfEllipse.setMajorRadius(majorRadius);
    arcOfEllipse.setMinorRadius(minorRadius);
    arcOfEllipse.setRange(startParam, endParam, true);

    // Act
    auto ptStart = Sketcher::SketchObject::getPoint(&arcOfEllipse, Sketcher::PointPos::start);
    auto ptMid = Sketcher::SketchObject::getPoint(&arcOfEllipse, Sketcher::PointPos::mid);
    auto ptEnd = Sketcher::SketchObject::getPoint(&arcOfEllipse, Sketcher::PointPos::end);
    // TODO: Maybe we want this to give an error instead of some default value
    [[maybe_unused]] auto ptNone
        = Sketcher::SketchObject::getPoint(&arcOfEllipse, Sketcher::PointPos::none);

    // Assert
    // NOTE: parameters for arc of ellipse are CCW angles from positive x-axis
    EXPECT_DOUBLE_EQ(ptStart[0], 1.0 + cos(startParam) * majorRadius);
    EXPECT_DOUBLE_EQ(ptStart[1], 2.0 + sin(startParam) * minorRadius);
    EXPECT_DOUBLE_EQ(ptEnd[0], 1.0 + cos(endParam) * majorRadius);
    EXPECT_DOUBLE_EQ(ptEnd[1], 2.0 + sin(endParam) * minorRadius);
    EXPECT_DOUBLE_EQ(ptMid[0], 1.0);
    EXPECT_DOUBLE_EQ(ptMid[1], 2.0);
}

TEST_F(SketchObjectTest, testGetPointFromGeomArcOfHyperbola)
{
    // Arrange
    Base::Vector3d coordsCenter(1.0, 2.0, 0.0);
    double majorRadius = 4.0;
    double minorRadius = 3.0;
    double startParam = std::numbers::pi / 3, endParam = std::numbers::pi * 1.5;
    Part::GeomArcOfHyperbola arcOfHyperbola;
    arcOfHyperbola.setCenter(coordsCenter);
    arcOfHyperbola.setMajorRadius(majorRadius);
    arcOfHyperbola.setMinorRadius(minorRadius);
    arcOfHyperbola.setRange(startParam, endParam, true);

    // Act
    [[maybe_unused]] auto ptStart
        = Sketcher::SketchObject::getPoint(&arcOfHyperbola, Sketcher::PointPos::start);
    auto ptMid = Sketcher::SketchObject::getPoint(&arcOfHyperbola, Sketcher::PointPos::mid);
    [[maybe_unused]] auto ptEnd
        = Sketcher::SketchObject::getPoint(&arcOfHyperbola, Sketcher::PointPos::end);
    // TODO: Maybe we want this to give an error instead of some default value
    [[maybe_unused]] auto ptNone
        = Sketcher::SketchObject::getPoint(&arcOfHyperbola, Sketcher::PointPos::none);

    // Assert
    // FIXME: Figure out how this is defined
    // EXPECT_DOUBLE_EQ(ptStart[0], 1.0);
    // EXPECT_DOUBLE_EQ(ptStart[1], 2.0);
    // EXPECT_DOUBLE_EQ(ptEnd[0], 1.0);
    // EXPECT_DOUBLE_EQ(ptEnd[1], 2.0);
    EXPECT_DOUBLE_EQ(ptMid[0], 1.0);
    EXPECT_DOUBLE_EQ(ptMid[1], 2.0);
}

TEST_F(SketchObjectTest, testGetPointFromGeomArcOfParabola)
{
    // Arrange
    Base::Vector3d coordsCenter(1.0, 2.0, 0.0);
    double focal = 3.0;
    double startParam = std::numbers::pi / 3, endParam = std::numbers::pi * 1.5;
    Part::GeomArcOfParabola arcOfParabola;
    arcOfParabola.setCenter(coordsCenter);
    arcOfParabola.setFocal(focal);
    arcOfParabola.setRange(startParam, endParam, true);

    // Act
    [[maybe_unused]] auto ptStart
        = Sketcher::SketchObject::getPoint(&arcOfParabola, Sketcher::PointPos::start);
    auto ptMid = Sketcher::SketchObject::getPoint(&arcOfParabola, Sketcher::PointPos::mid);
    [[maybe_unused]] auto ptEnd
        = Sketcher::SketchObject::getPoint(&arcOfParabola, Sketcher::PointPos::end);
    // TODO: Maybe we want this to give an error instead of some default value
    [[maybe_unused]] auto ptNone
        = Sketcher::SketchObject::getPoint(&arcOfParabola, Sketcher::PointPos::none);

    // Assert
    // FIXME: Figure out how this is defined
    // EXPECT_DOUBLE_EQ(ptStart[0], 1.0);
    // EXPECT_DOUBLE_EQ(ptStart[1], 2.0);
    // EXPECT_DOUBLE_EQ(ptEnd[0], 1.0);
    // EXPECT_DOUBLE_EQ(ptEnd[1], 2.0);
    EXPECT_DOUBLE_EQ(ptMid[0], 1.0);
    EXPECT_DOUBLE_EQ(ptMid[1], 2.0);
}

TEST_F(SketchObjectTest, testGetPointFromGeomBSplineCurveNonPeriodic)
{
    // Arrange
    int degree = 3;
    std::vector<Base::Vector3d> poles;
    poles.emplace_back(1, 0, 0);
    poles.emplace_back(1, 1, 0);
    poles.emplace_back(1, 0.5, 0);
    poles.emplace_back(0, 1, 0);
    poles.emplace_back(0, 0, 0);
    std::vector<double> weights(5, 1.0);
    std::vector<double> knotsNonPeriodic = {0.0, 1.0, 2.0};
    std::vector<int> multiplicitiesNonPeriodic = {degree + 1, 1, degree + 1};
    Part::GeomBSplineCurve
        nonPeriodicBSpline(poles, weights, knotsNonPeriodic, multiplicitiesNonPeriodic, degree, false);

    // Act
    auto ptStart = Sketcher::SketchObject::getPoint(&nonPeriodicBSpline, Sketcher::PointPos::start);
    // TODO: Maybe we want this to give an error instead of some default value
    [[maybe_unused]] auto ptMid
        = Sketcher::SketchObject::getPoint(&nonPeriodicBSpline, Sketcher::PointPos::mid);
    auto ptEnd = Sketcher::SketchObject::getPoint(&nonPeriodicBSpline, Sketcher::PointPos::end);
    // TODO: Maybe we want this to give an error instead of some default value
    [[maybe_unused]] auto ptNone
        = Sketcher::SketchObject::getPoint(&nonPeriodicBSpline, Sketcher::PointPos::none);

    // Assert
    EXPECT_DOUBLE_EQ(ptStart[0], poles.front()[0]);
    EXPECT_DOUBLE_EQ(ptStart[1], poles.front()[1]);
    EXPECT_DOUBLE_EQ(ptEnd[0], poles.back()[0]);
    EXPECT_DOUBLE_EQ(ptEnd[1], poles.back()[1]);
}

TEST_F(SketchObjectTest, testGetPointFromGeomBSplineCurvePeriodic)
{
    // Arrange
    int degree = 3;
    std::vector<Base::Vector3d> poles;
    poles.emplace_back(1, 0, 0);
    poles.emplace_back(1, 1, 0);
    poles.emplace_back(1, 0.5, 0);
    poles.emplace_back(0, 1, 0);
    poles.emplace_back(0, 0, 0);
    std::vector<double> weights(5, 1.0);
    std::vector<double> knotsPeriodic = {0.0, 0.3, 1.0, 1.5, 1.8, 2.0};
    std::vector<int> multiplicitiesPeriodic(6, 1);
    Part::GeomBSplineCurve
        periodicBSpline(poles, weights, knotsPeriodic, multiplicitiesPeriodic, degree, true);

    // Act
    // TODO: Maybe we want this to give an error instead of some default value
    auto ptStart = Sketcher::SketchObject::getPoint(&periodicBSpline, Sketcher::PointPos::start);
    // TODO: Maybe we want this to give an error instead of some default value
    [[maybe_unused]] auto ptMid
        = Sketcher::SketchObject::getPoint(&periodicBSpline, Sketcher::PointPos::mid);
    // TODO: Maybe we want this to give an error instead of some default value
    auto ptEnd = Sketcher::SketchObject::getPoint(&periodicBSpline, Sketcher::PointPos::end);
    // TODO: Maybe we want this to give an error instead of some default value
    [[maybe_unused]] auto ptNone
        = Sketcher::SketchObject::getPoint(&periodicBSpline, Sketcher::PointPos::none);

    // Assert
    // With non-trivial values for weights, knots, mults, etc, getting the coordinates is
    // non-trivial as well. This is the best we can do.
    EXPECT_DOUBLE_EQ(ptStart[0], ptEnd[0]);
    EXPECT_DOUBLE_EQ(ptStart[1], ptEnd[1]);
}

TEST_F(SketchObjectTest, testConstraintAfterDeletingGeo)
{
    // Arrange
    int geoId1 = 42, geoId2 = 10, geoId3 = 0, geoId4 = -8;

    Sketcher::Constraint* nullConstr = nullptr;

    Sketcher::Constraint constr1;
    constr1.Type = Sketcher::ConstraintType::Coincident;
    constr1.First = geoId1;
    constr1.FirstPos = Sketcher::PointPos::start;
    constr1.Second = geoId2;
    constr1.SecondPos = Sketcher::PointPos::end;

    Sketcher::Constraint constr2;
    constr2.Type = Sketcher::ConstraintType::Tangent;
    constr2.First = geoId4;
    constr2.FirstPos = Sketcher::PointPos::none;
    constr2.Second = geoId3;
    constr2.SecondPos = Sketcher::PointPos::none;
    constr2.Third = geoId1;
    constr2.ThirdPos = Sketcher::PointPos::start;

    // Act
    auto nullConstrAfter = getObject()->getConstraintAfterDeletingGeo(nullConstr, 5);

    // Assert
    EXPECT_EQ(nullConstrAfter, nullptr);

    // Act
    getObject()->changeConstraintAfterDeletingGeo(nullConstr, 5);

    // Assert
    EXPECT_EQ(nullConstr, nullptr);

    // Act
    // delete typical in-sketch geo
    auto constr1PtrAfter1 = getObject()->getConstraintAfterDeletingGeo(&constr1, 5);
    // delete external geo (negative id)
    auto constr1PtrAfter2 = getObject()->getConstraintAfterDeletingGeo(&constr1, -5);
    // Delete a geo involved in the constraint
    auto constr1PtrAfter3 = getObject()->getConstraintAfterDeletingGeo(&constr1, 10);

    // Assert
    EXPECT_EQ(constr1.Type, Sketcher::ConstraintType::Coincident);
    EXPECT_EQ(constr1.First, geoId1);
    EXPECT_EQ(constr1.Second, geoId2);
    EXPECT_EQ(constr1PtrAfter1->First, geoId1 - 1);
    EXPECT_EQ(constr1PtrAfter1->Second, geoId2 - 1);
    EXPECT_EQ(constr1PtrAfter2->Third, Sketcher::GeoEnum::GeoUndef);
    EXPECT_EQ(constr1PtrAfter3.get(), nullptr);

    // Act
    getObject()->changeConstraintAfterDeletingGeo(&constr2, -3);

    // Assert
    EXPECT_EQ(constr2.Type, Sketcher::ConstraintType::Tangent);
    EXPECT_EQ(constr2.First, geoId4 + 1);
    EXPECT_EQ(constr2.Second, geoId3);
    EXPECT_EQ(constr2.Third, geoId1);

    // Act
    // Delete a geo involved in the constraint
    getObject()->changeConstraintAfterDeletingGeo(&constr2, 0);

    // Assert
    EXPECT_EQ(constr2.Type, Sketcher::ConstraintType::None);
}

TEST_F(SketchObjectTest, testDeleteExposeInternalGeometryOfEllipse)
{
    // Arrange
    Part::GeomEllipse ellipse;
    setupEllipse(ellipse);
    int geoId = getObject()->addGeometry(&ellipse);

    // Act
    getObject()->deleteUnusedInternalGeometryAndUpdateGeoId(geoId);

    // Assert
    // Ensure there's only one curve
    EXPECT_EQ(getObject()->getHighestCurveIndex(), 0);

    // Act
    // "Expose" internal geometry
    getObject()->exposeInternalGeometry(geoId);

    // Assert
    // Ensure all internal geometry is satisfied
    // TODO: Also try to ensure types of geometries that have this type
    const auto constraints = getObject()->Constraints.getValues();
    for (auto alignmentType :
         {Sketcher::InternalAlignmentType::EllipseMajorDiameter,
          Sketcher::InternalAlignmentType::EllipseMinorDiameter,
          Sketcher::InternalAlignmentType::EllipseFocus1,
          Sketcher::InternalAlignmentType::EllipseFocus2}) {
        // TODO: Ensure there exists one and only one curve with this type
        int numConstraintsOfThisType = std::count_if(
            constraints.begin(),
            constraints.end(),
            [&geoId, &alignmentType](const auto* constr) {
                return constr->Type == Sketcher::ConstraintType::InternalAlignment
                    && constr->AlignmentType == alignmentType && constr->Second == geoId;
            }
        );
        EXPECT_EQ(numConstraintsOfThisType, 1);
    }

    // Act
    // Delete internal geometry (again)
    getObject()->deleteUnusedInternalGeometryAndUpdateGeoId(geoId);

    // Assert
    // Ensure there's only one curve
    EXPECT_EQ(getObject()->getHighestCurveIndex(), 0);
}

TEST_F(SketchObjectTest, testDeleteExposeInternalGeometryOfHyperbola)
{
    // Arrange
    Part::GeomArcOfHyperbola aoh;
    setupArcOfHyperbola(aoh);
    int geoId = getObject()->addGeometry(&aoh);

    // Act
    getObject()->deleteUnusedInternalGeometryAndUpdateGeoId(geoId);

    // Assert
    // Ensure there's only one curve
    EXPECT_EQ(getObject()->getHighestCurveIndex(), 0);

    // Act
    // "Expose" internal geometry
    getObject()->exposeInternalGeometry(geoId);

    // Assert
    // Ensure all internal geometry is satisfied
    // TODO: Also try to ensure types of geometries that have this type
    const auto constraints = getObject()->Constraints.getValues();
    for (auto alignmentType :
         {Sketcher::InternalAlignmentType::HyperbolaMajor,
          Sketcher::InternalAlignmentType::HyperbolaMinor,
          Sketcher::InternalAlignmentType::HyperbolaFocus}) {
        // TODO: Ensure there exists one and only one curve with this type
        int numConstraintsOfThisType = std::count_if(
            constraints.begin(),
            constraints.end(),
            [&geoId, &alignmentType](const auto* constr) {
                return constr->Type == Sketcher::ConstraintType::InternalAlignment
                    && constr->AlignmentType == alignmentType && constr->Second == geoId;
            }
        );
        EXPECT_EQ(numConstraintsOfThisType, 1);
    }

    // Act
    // Delete internal geometry (again)
    getObject()->deleteUnusedInternalGeometryAndUpdateGeoId(geoId);

    // Assert
    // Ensure there's only one curve
    EXPECT_EQ(getObject()->getHighestCurveIndex(), 0);
}

TEST_F(SketchObjectTest, testDeleteExposeInternalGeometryOfParabola)
{
    // Arrange
    Part::GeomArcOfParabola aoh;
    setupArcOfParabola(aoh);
    int geoId = getObject()->addGeometry(&aoh);

    // Act
    getObject()->deleteUnusedInternalGeometryAndUpdateGeoId(geoId);

    // Assert
    // Ensure there's only one curve
    EXPECT_EQ(getObject()->getHighestCurveIndex(), 0);

    // Act
    // "Expose" internal geometry
    getObject()->exposeInternalGeometry(geoId);

    // Assert
    // Ensure all internal geometry is satisfied
    // TODO: Also try to ensure types of geometries that have this type
    const auto constraints = getObject()->Constraints.getValues();
    for (auto alignmentType :
         {Sketcher::InternalAlignmentType::ParabolaFocalAxis,
          Sketcher::InternalAlignmentType::ParabolaFocus}) {
        // TODO: Ensure there exists one and only one curve with this type
        int numConstraintsOfThisType = std::count_if(
            constraints.begin(),
            constraints.end(),
            [&geoId, &alignmentType](const auto* constr) {
                return constr->Type == Sketcher::ConstraintType::InternalAlignment
                    && constr->AlignmentType == alignmentType && constr->Second == geoId;
            }
        );
        EXPECT_EQ(numConstraintsOfThisType, 1);
    }

    // Act
    // Delete internal geometry (again)
    getObject()->deleteUnusedInternalGeometryAndUpdateGeoId(geoId);

    // Assert
    // Ensure there's only one curve
    EXPECT_EQ(getObject()->getHighestCurveIndex(), 0);
}

TEST_F(SketchObjectTest, testDeleteExposeInternalGeometryOfBSpline)
{
    // NOTE: We test only non-periodic B-spline here. Periodic B-spline should behave exactly the
    // same.

    // Arrange
    auto nonPeriodicBSpline = createTypicalNonPeriodicBSpline();
    int geoId = getObject()->addGeometry(nonPeriodicBSpline.get());

    // Act
    getObject()->deleteUnusedInternalGeometryAndUpdateGeoId(geoId);

    // Assert
    // Ensure there's only one curve
    EXPECT_EQ(getObject()->getHighestCurveIndex(), 0);

    // Act
    // "Expose" internal geometry
    getObject()->exposeInternalGeometry(geoId);

    // Assert
    // Ensure all internal geometry is satisfied
    // TODO: Also try to ensure types of geometries that have this type
    const auto constraints = getObject()->Constraints.getValues();
    std::map<Sketcher::InternalAlignmentType, int> numConstraintsOfThisType;
    for (auto alignmentType :
         {Sketcher::InternalAlignmentType::BSplineControlPoint,
          Sketcher::InternalAlignmentType::BSplineKnotPoint}) {
        // TODO: Ensure there exists one and only one curve with this type
        numConstraintsOfThisType[alignmentType] = std::count_if(
            constraints.begin(),
            constraints.end(),
            [&geoId, &alignmentType](const auto* constr) {
                return constr->Type == Sketcher::ConstraintType::InternalAlignment
                    && constr->AlignmentType == alignmentType && constr->Second == geoId;
            }
        );
    }
    EXPECT_EQ(
        numConstraintsOfThisType[Sketcher::InternalAlignmentType::BSplineControlPoint],
        nonPeriodicBSpline->countPoles()
    );
    EXPECT_EQ(
        numConstraintsOfThisType[Sketcher::InternalAlignmentType::BSplineKnotPoint],
        nonPeriodicBSpline->countKnots()
    );

    // Act
    // Delete internal geometry (again)
    getObject()->deleteUnusedInternalGeometryAndUpdateGeoId(geoId);

    // Assert
    // Ensure there's only one curve
    EXPECT_EQ(getObject()->getHighestCurveIndex(), 0);
}

// TODO: Needs to be done for other curves too but currently they are working as intended
TEST_F(SketchObjectTest, testDeleteOnlyUnusedInternalGeometryOfBSpline)
{
    // NOTE: We test only non-periodic B-spline here. Periodic B-spline should behave exactly the
    // same.

    // Arrange
    auto nonPeriodicBSpline = createTypicalNonPeriodicBSpline();
    int geoIdBsp = getObject()->addGeometry(nonPeriodicBSpline.get());
    // Ensure "exposed" internal geometry
    getObject()->exposeInternalGeometry(geoIdBsp);
    Base::Vector3d coords(1.0, 1.0, 0.0);
    Part::GeomPoint point(coords);
    int geoIdPnt = getObject()->addGeometry(&point);
    const auto constraints = getObject()->Constraints.getValues();
    auto it = std::find_if(constraints.begin(), constraints.end(), [&geoIdBsp](const auto* constr) {
        return constr->Type == Sketcher::ConstraintType::InternalAlignment
            && constr->AlignmentType == Sketcher::InternalAlignmentType::BSplineControlPoint
            && constr->Second == geoIdBsp && constr->InternalAlignmentIndex == 1;
    });
    // One Assert to avoid
    EXPECT_NE(it, constraints.end());
    auto constraint = std::make_unique<Sketcher::Constraint>();
    constraint->Type = Sketcher::ConstraintType::Coincident;
    constraint->First = geoIdPnt;
    constraint->FirstPos = Sketcher::PointPos::start;
    constraint->Second = (*it)->First;
    constraint->SecondPos = Sketcher::PointPos::mid;
    getObject()->addConstraint(std::move(constraint));

    // Act
    getObject()->deleteUnusedInternalGeometryAndUpdateGeoId(geoIdBsp);

    // Assert
    // Ensure there are 3 curves: the B-spline, its pole, and the point coincident on the pole
    EXPECT_EQ(getObject()->getHighestCurveIndex(), 2);
}

auto setupAngleConstraint(Sketcher::SketchObject* obj, const std::string& expr)
{
    auto constraint = std::make_unique<Sketcher::Constraint>();
    constraint->Type = Sketcher::ConstraintType::Angle;
    auto id = obj->addConstraint(constraint.get());
    obj->setExpression(obj->Constraints.createPath(id), App::Expression::parse(obj, expr));
    return std::tuple {std::move(constraint), id};
}

TEST_F(SketchObjectTest, testReverseAngleConstraintToSupplementaryExpressionNoUnits1)
{
    auto [constraint, id] = setupAngleConstraint(getObject(), "180 - 60");
    getObject()->reverseAngleConstraintToSupplementary(constraint.get(), id);
    EXPECT_EQ(std::string("60"), getObject()->getConstraintExpression(id));
}

TEST_F(SketchObjectTest, testReverseAngleConstraintToSupplementaryExpressionNoUnits2)
{
    auto [constraint, id] = setupAngleConstraint(getObject(), "60");
    getObject()->reverseAngleConstraintToSupplementary(constraint.get(), id);
    EXPECT_EQ(std::string("180 - 60"), getObject()->getConstraintExpression(id));
}

TEST_F(SketchObjectTest, testReverseAngleConstraintToSupplementaryExpressionWithUnits1)
{
    auto [constraint, id] = setupAngleConstraint(getObject(), "180 ° - 60 °");
    getObject()->reverseAngleConstraintToSupplementary(constraint.get(), id);
    EXPECT_EQ(std::string("60 °"), getObject()->getConstraintExpression(id));
}

TEST_F(SketchObjectTest, testReverseAngleConstraintToSupplementaryExpressionWithUnits2)
{
    auto [constraint, id] = setupAngleConstraint(getObject(), "60 °");
    getObject()->reverseAngleConstraintToSupplementary(constraint.get(), id);
    EXPECT_EQ(std::string("180 ° - 60 °"), getObject()->getConstraintExpression(id));
}

TEST_F(SketchObjectTest, testReverseAngleConstraintToSupplementaryExpressionWithUnits3)
{
    auto [constraint, id] = setupAngleConstraint(getObject(), "60 deg");
    getObject()->reverseAngleConstraintToSupplementary(constraint.get(), id);
    EXPECT_EQ(std::string("180 ° - 60 deg"), getObject()->getConstraintExpression(id));
}

TEST_F(SketchObjectTest, testReverseAngleConstraintToSupplementaryExpressionWithUnits4)
{
    auto [constraint, id] = setupAngleConstraint(getObject(), "1rad");
    getObject()->reverseAngleConstraintToSupplementary(constraint.get(), id);
    EXPECT_EQ(std::string("180 ° - 1 rad"), getObject()->getConstraintExpression(id));
}

TEST_F(SketchObjectTest, testReverseAngleConstraintToSupplementaryExpressionApplyAndReverse1)
{
    auto [constraint, id] = setupAngleConstraint(getObject(), "180");
    getObject()->reverseAngleConstraintToSupplementary(constraint.get(), id);
    getObject()->reverseAngleConstraintToSupplementary(constraint.get(), id);
    EXPECT_EQ(std::string("180"), getObject()->getConstraintExpression(id));
}

TEST_F(SketchObjectTest, testReverseAngleConstraintToSupplementaryExpressionApplyAndReverse2)
{
    auto [constraint, id] = setupAngleConstraint(getObject(), "(30 + 15) * 2 / 3");
    getObject()->reverseAngleConstraintToSupplementary(constraint.get(), id);
    auto supExpr = getObject()->getConstraintExpression(id);
    getObject()->reverseAngleConstraintToSupplementary(constraint.get(), id);
    EXPECT_EQ(std::string("180 - (30 + 15) * 2 / 3"), supExpr);
    EXPECT_EQ(std::string("(30 + 15) * 2 / 3"), getObject()->getConstraintExpression(id));
}

TEST_F(SketchObjectTest, testReverseAngleConstraintToSupplementaryExpressionSimple)
{
    auto [constraint, id] = setupAngleConstraint(getObject(), "180 - (60)");
    getObject()->reverseAngleConstraintToSupplementary(constraint.get(), id);
    EXPECT_EQ(std::string("60"), getObject()->getConstraintExpression(id));
}

TEST_F(SketchObjectTest, testReverseAngleConstraintToSupplementaryExpressionApplyAndReverse)
{
    auto [constraint, id] = setupAngleConstraint(getObject(), "32 °");
    getObject()->reverseAngleConstraintToSupplementary(constraint.get(), id);
    getObject()->reverseAngleConstraintToSupplementary(constraint.get(), id);
    EXPECT_EQ(std::string("32 °"), getObject()->getConstraintExpression(id));
}

TEST_F(SketchObjectTest, testReverseAngleConstraintToSupplementaryExpressionFunction)
{
    auto [constraint, id] = setupAngleConstraint(getObject(), "atan(0.03)");
    getObject()->reverseAngleConstraintToSupplementary(constraint.get(), id);
    auto supExpr = getObject()->getConstraintExpression(id);
    getObject()->reverseAngleConstraintToSupplementary(constraint.get(), id);
    EXPECT_EQ(std::string("180 ° - atan(0.03)"), supExpr);
    EXPECT_EQ(std::string("atan(0.03)"), getObject()->getConstraintExpression(id));
}

TEST_F(SketchObjectTest, testGetElementName)
{
    // Arrange
    Base::Vector3d p1(0.0, 0.0, 0.0), p2(1.0, 0.0, 0.0);
    std::unique_ptr<Part::Geometry> geoline(new Part::GeomLineSegment());
    static_cast<Part::GeomLineSegment*>(geoline.get())->setPoints(p1, p2);
    auto id = getObject()->addGeometry(geoline.get());
    long tag;
    getObject()->getGeometryId(id, tag);  // We need to look up the tag that got assigned
    std::ostringstream oss;
    oss << "g" << tag;
    auto tagName = oss.str();
    getObject()->recomputeFeature();  // or ->execute()
    // Act
    // unless it's Export, we are really just testing the superclass App::GeoFeature::getElementName
    // call.
    auto forward_normal_name = getObject()->getElementName(
        (tagName + ";SKT").c_str(),
        App::GeoFeature::ElementNameType::Normal
    );
    auto reverse_normal_name
        = getObject()->getElementName("Vertex2", App::GeoFeature::ElementNameType::Normal);
    auto reverse_export_name
        = getObject()->getElementName("Vertex1", App::GeoFeature::ElementNameType::Export);
    auto map = getObject()->Shape.getShape().getElementMap();
    ASSERT_EQ(map.size(), 3);
    EXPECT_STREQ(map[0].name.toString().c_str(), (tagName + ";SKT").c_str());
    EXPECT_EQ(map[0].index.toString(), "Edge1");
    EXPECT_STREQ(map[1].name.toString().c_str(), (tagName + "v1;SKT").c_str());
    EXPECT_EQ(map[1].index.toString(), "Vertex1");
    EXPECT_STREQ(map[2].name.toString().c_str(), (tagName + "v2;SKT").c_str());
    EXPECT_EQ(map[2].index.toString(), "Vertex2");
    // Assert
    EXPECT_STREQ(forward_normal_name.newName.c_str(), (";" + tagName + ";SKT.Edge1").c_str());
    EXPECT_STREQ(forward_normal_name.oldName.c_str(), "Edge1");
    EXPECT_STREQ(reverse_normal_name.newName.c_str(), (";" + tagName + "v2;SKT.Vertex2").c_str());
    EXPECT_STREQ(reverse_normal_name.oldName.c_str(), "Vertex2");
    EXPECT_STREQ(reverse_export_name.newName.c_str(), (";" + tagName + "v1;SKT.Vertex1").c_str());
    EXPECT_STREQ(reverse_export_name.oldName.c_str(), "Vertex1");
}

// Run in a child process so a documentless binding regression is a test failure,
// rather than terminating the remaining Sketcher tests.
TEST_F(SketchObjectTest, attachExternalRejectsDocumentlessSketch)
{
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    ASSERT_EXIT(
        {
            Py_Initialize();
            Base::PyGILStateLocker gil;
            Sketcher::SketchObject sketch;
            PyObject* object = sketch.getPyObject();
            PyObject* result =
                PyObject_CallMethod(object, "attachExternal", "iss", -3, "Source", "Edge1");
            const bool rejected = !result && PyErr_ExceptionMatches(PyExc_ValueError);
            Py_XDECREF(result);
            PyErr_Clear();
            Py_DECREF(object);
            std::_Exit(rejected ? 0 : 1);
        },
        ::testing::ExitedWithCode(0),
        "");
}

// Real, separately owned lines in complete-geometry order: internal, external, V, H.
TEST_F(SketchObjectTest, DrawGeoListRejectsPartitionAliases)
{
    std::vector<Part::Geometry*> lines;
    for (int i = 0; i < 4; ++i) {
        auto line = std::make_unique<Part::GeomLineSegment>();
        line->setPoints(Base::Vector3d(0, double(i), 0), Base::Vector3d(10, double(i), 0));
        if (i == 2) {
            line->setPoints(Base::Vector3d(), Base::Vector3d(0, 1, 0));
        }
        if (i == 3) {
            line->setPoints(Base::Vector3d(), Base::Vector3d(1, 0, 0));
        }
        Sketcher::GeometryFacade::getFacade(line.get());
        lines.push_back(line.release());
    }
    auto list = Sketcher::GeoList::getGeoListModel(std::move(lines), 1, true);
    for (const int id : {0, -3, -2, -1}) {
        const auto index = id < 0 ? int(list.geomlist.size()) + id : id;
        EXPECT_EQ(list.getGeometryFromGeoId(id), list.geomlist[index]);
        EXPECT_NO_THROW(list.getPoint(id, Sketcher::PointPos::start));
    }
    auto missing = Sketcher::ExternalGeometryFacade::getFacade(list.geomlist[1]);
    missing->setFlag(Sketcher::ExternalGeometryExtension::Missing);
    EXPECT_NE(list.getGeometryFromGeoId(-3), nullptr);
    EXPECT_TRUE(list.isGeoIdValid(Sketcher::GeoEnum::GeoUndef, true));
    EXPECT_FALSE(list.isGeoIdValid(Sketcher::GeoEnum::GeoUndef));
    EXPECT_FALSE(list.isGeoIdValid(1, true));
    EXPECT_FALSE(list.isGeoIdValid(-4, true));
    EXPECT_EQ(list.getGeometryFromGeoId(1), nullptr);
    EXPECT_EQ(list.getGeometryFromGeoId(-4), nullptr);
    EXPECT_THROW(list.getPoint(1, Sketcher::PointPos::start), Base::IndexError);
    EXPECT_THROW(list.getPoint(-4, Sketcher::PointPos::start), Base::IndexError);
    EXPECT_EQ(Sketcher::GeoList::getGeometryFromGeoId(list.geomlist, 4), nullptr);
    EXPECT_EQ(Sketcher::GeoList::getGeometryFromGeoId(list.geomlist, -5), nullptr);
    std::unique_ptr<const Sketcher::GeometryFacade> positive(list.getGeometryFacadeFromGeoId(1));
    std::unique_ptr<const Sketcher::GeometryFacade> negative(list.getGeometryFacadeFromGeoId(-4));
    EXPECT_EQ(positive, nullptr);
    EXPECT_EQ(negative, nullptr);
    auto facadeList = Sketcher::getGeoListFacade(list);
    EXPECT_EQ(facadeList.getGeometryFromGeoId(1), nullptr);
    EXPECT_EQ(facadeList.getGeometryFacadeFromGeoId(-4), nullptr);
    EXPECT_EQ(facadeList.getGeometryFromGeoId(-3), list.geomlist[1]);
}

TEST_F(SketchObjectTest, DrawGeoListRejectsInvalidCounts)
{
    auto complete = getObject()->getCompleteGeometry(); // Document-owned H/V axes.
    ASSERT_EQ(complete.size(), 2);
    for (int count : {-1, 1, 3}) {
        auto list = Sketcher::GeoList::getGeoListModel(complete, count);
        EXPECT_EQ(list.getGeometryFromGeoId(-1), nullptr) << count;
        EXPECT_FALSE(list.isGeoIdValid(Sketcher::GeoEnum::GeoUndef, true));
        EXPECT_THROW(list.getPoint(-1, Sketcher::PointPos::start), Base::IndexError);
    }
}

TEST_F(SketchObjectTest, DrawGeoListRejectsUndefEvenInLargeLists)
{
    std::vector<Part::Geometry*> lines;
    for (int i = 0; i < 2003; ++i) {
        auto line = std::make_unique<Part::GeomLineSegment>();
        line->setPoints(Base::Vector3d(0, double(i), 0), Base::Vector3d(10, double(i), 0));
        if (i == 2001) {
            line->setPoints(Base::Vector3d(), Base::Vector3d(0, 1, 0));
        }
        if (i == 2002) {
            line->setPoints(Base::Vector3d(), Base::Vector3d(1, 0, 0));
        }
        Sketcher::GeometryFacade::getFacade(line.get());
        lines.push_back(line.release());
    }
    auto list = Sketcher::GeoList::getGeoListModel(std::move(lines), 1, true);
    EXPECT_EQ(list.getGeometryFromGeoId(Sketcher::GeoEnum::GeoUndef), nullptr);
    EXPECT_THROW(list.getPoint(Sketcher::GeoEnum::GeoUndef, Sketcher::PointPos::start),
                 Base::IndexError);
    std::unique_ptr<const Sketcher::GeometryFacade> facade(
        list.getGeometryFacadeFromGeoId(Sketcher::GeoEnum::GeoUndef));
    EXPECT_EQ(facade, nullptr);
}

// No GUI edit fixture: exercise the exact owned-input queries used by the renderers.
TEST_F(SketchObjectTest, PresentationInputsSurviveOwnerReplacementAndRejectInvalidPoints)
{
    auto line = std::make_unique<Part::GeomLineSegment>();
    line->setPoints(Base::Vector3d(3, 4, 0), Base::Vector3d(11, 4, 0));
    getObject()->addGeometry(line.get());
    auto geometry = getObject()->getGeoListFacade();
    for (auto& facade : geometry.geomlist) {
        facade = Sketcher::GeometryFacade::getFacade(facade->clone(), true);
    }
    auto group = std::make_unique<Sketcher::Constraint>();
    group->Type = Sketcher::Group;
    group->setElement(0, Sketcher::GeoElementId(0, Sketcher::PointPos::none));
    group->setElement(1, Sketcher::GeoElementId(1, Sketcher::PointPos::none));
    std::unique_ptr<Sketcher::Constraint> capturedGroup(group->clone());
    std::vector<Sketcher::Constraint*> constraints {capturedGroup.get()};
    group->setElement(1, Sketcher::GeoElementId(2, Sketcher::PointPos::none));
    group.reset();
    getObject()->delGeometry(0);
    using namespace SketcherGui::PresentationInputs;
    EXPECT_EQ(groupHandle(constraints, 1), 0);
    EXPECT_EQ(groupHandle(constraints, 2), 2);
    EXPECT_EQ(groupHandle(constraints, -3), -3);
    EXPECT_EQ(geometry.getPoint(0, Sketcher::PointPos::start), Base::Vector3d(3, 4, 0));
    Sketcher::Constraint constraint;
    constraint.Type = Sketcher::Distance;
    constraint.First = 0;
    constraint.FirstPos = Sketcher::PointPos::start;
    EXPECT_TRUE(hasAvailableGeometry(geometry, constraint));
    constraint.FirstPos = static_cast<Sketcher::PointPos>(99);
    EXPECT_FALSE(hasAvailableGeometry(geometry, constraint));
    constraint.FirstPos = Sketcher::PointPos::mid;
    EXPECT_FALSE(hasAvailableGeometry(geometry, constraint));
    constraint.FirstPos = Sketcher::PointPos::end;
    EXPECT_TRUE(hasAvailableGeometry(geometry, constraint));
    constraint.First = -3;
    EXPECT_FALSE(hasAvailableGeometry(geometry, constraint));
    constraint.First = Sketcher::GeoEnum::GeoUndef;
    EXPECT_FALSE(hasAvailableGeometry(geometry, constraint));
}

// Exercise the same addCopy path used by the rectangular-array Python binding.
TEST_F(SketchObjectTest, RectangularArrayCloneFollowsPointDistance)
{
    auto* sketch = getObject();
    Part::GeomLineSegment first, second;
    first.setPoints(Base::Vector3d(0, 0, 0), Base::Vector3d(4, 0, 0));
    second.setPoints(Base::Vector3d(10, 0, 0), Base::Vector3d(14, 0, 0));
    ASSERT_EQ(sketch->addGeometry(&first), 0);
    ASSERT_EQ(sketch->addGeometry(&second), 1);
    auto distance = std::make_unique<Sketcher::Constraint>();
    distance->Type = Sketcher::Distance;
    distance->First = 0;
    distance->FirstPos = Sketcher::PointPos::start;
    distance->Second = 1;
    distance->SecondPos = Sketcher::PointPos::start;
    distance->setValue(10.0);
    const int datum = sketch->addConstraint(std::move(distance));
    ASSERT_GE(datum, 0);
    ASSERT_GE(sketch->addCopy({0, 1}, Base::Vector3d(40, 0, 0), false, true, 2, 1, false), 3);
    ASSERT_EQ(sketch->solve(), Sketcher::SketchSolveStatus::Success);
    auto separation = [sketch](int firstId, int secondId) {
        return (sketch->getPoint(secondId, Sketcher::PointPos::start)
                - sketch->getPoint(firstId, Sketcher::PointPos::start))
            .Length();
    };
    EXPECT_NEAR(separation(2, 3), 10.0, 1e-5);
    ASSERT_EQ(sketch->setDatum(datum, 20.0), Sketcher::SketchSolveStatus::Success);
    ASSERT_NE(sketch->getDocument(), nullptr);
    sketch->getDocument()->recompute();
    ASSERT_EQ(sketch->solve(), Sketcher::SketchSolveStatus::Success);
    EXPECT_NEAR(separation(0, 1), 20.0, 1e-5);
    EXPECT_NEAR(separation(2, 3), 20.0, 1e-5);
}

TEST_F(SketchObjectTest, testNamedConstraintPaths)
{
    auto& constraints = getObject()->Constraints;
    const std::vector<std::string> names {"Width", "Shelf Depth", "W", "H", "pi", " W"};
    for (int i = 0; i < static_cast<int>(names.size()); ++i) {
        Part::GeomLineSegment line;
        line.setPoints(Base::Vector3d(0, i * 10, 0), Base::Vector3d(5, i * 10, 0));
        ASSERT_EQ(getObject()->addGeometry(&line), i);
        auto distance = std::make_unique<Sketcher::Constraint>();
        distance->Type = Sketcher::Distance;
        distance->First = i;
        distance->setValue(5.0);
        ASSERT_EQ(getObject()->addConstraint(std::move(distance)), i);
        ASSERT_EQ(getObject()->renameConstraint(i, names[i]), 0);
    }

    using Id = App::ObjectIdentifier;
    auto simple = Id(constraints) << Id::SimpleComponent("Width");
    auto map = Id(constraints) << Id::MapComponent(Id::String("Shelf Depth", true));
    auto range = Id(constraints) << Id::RangeComponent(0, 1);
    std::vector<Id> paths;
    ASSERT_NO_THROW(constraints.getPaths(paths));
    ASSERT_EQ(paths.size(), names.size());
    EXPECT_TRUE(paths[0].getPropertyComponent(1).isSimple());
    EXPECT_EQ(paths[0].getPropertyComponent(1).getName(), "Width");
    EXPECT_TRUE(paths[1].getPropertyComponent(1).isMap());
    EXPECT_EQ(paths[1].getPropertyComponent(1).getName(), "Shelf Depth");
    for (int i : {2, 3, 4}) {
        EXPECT_TRUE(paths[i].getPropertyComponent(1).isSimple());
        EXPECT_EQ(paths[i].getPropertyComponent(1).getName(), names[i]);
    }
    EXPECT_TRUE(paths[5].getPropertyComponent(1).isMap());
    EXPECT_EQ(paths[5].getPropertyComponent(1).getName(), names[5]);
    EXPECT_TRUE(constraints.canonicalPath(Id(constraints, 1)).getPropertyComponent(1).isMap());
    ASSERT_NO_THROW(EXPECT_TRUE(constraints.canonicalPath(map).getPropertyComponent(1).isMap()));
    EXPECT_EQ(constraints.getConstraint(simple)->Name, "Width");
    ASSERT_NO_THROW(EXPECT_EQ(constraints.getConstraint(map)->Name, "Shelf Depth"));
    constraints.setPathValue(simple, 8.0);
    ASSERT_NO_THROW(constraints.setPathValue(map, 9.0));
    Py::Object result;
    EXPECT_TRUE(constraints.getPyPathValue(simple, result));
    EXPECT_TRUE(constraints.getPyPathValue(map, result));
    EXPECT_FALSE(constraints.getPyPathValue(range, result));
    EXPECT_THROW(constraints.getConstraint(range), Base::ValueError);
    EXPECT_THROW(constraints.setPathValue(range, 1.0), Base::ValueError);
    EXPECT_THROW(constraints.canonicalPath(range), Base::ValueError);
}

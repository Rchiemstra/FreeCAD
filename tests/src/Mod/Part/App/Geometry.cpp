// SPDX-License-Identifier: LGPL-2.1-or-later

#include <gtest/gtest.h>

#include <algorithm>
#include <boost/core/ignore_unused.hpp>
#include <cmath>
#include <memory>
#include <numbers>
#include <stdexcept>
#include "Mod/Part/App/Geometry.h"
#include "Mod/Part/App/Geometry2d.h"
#include "Mod/Part/App/OCCConstructorError.h"
#include <Base/Interpreter.h>
#include <Base/Tools.h>
#include <src/App/InitApplication.h>
#include <BRepBuilderAPI_MakeVertex.hxx>
#include <Standard_Version.hxx>
#include <TColgp_Array1OfPnt2d.hxx>
#include "PartTestHelpers.h"
#include "App/MappedElement.h"

// using namespace Part;
// using namespace PartTestHelpers;

class GeometryTest: public ::testing::Test, public PartTestHelpers::PartTestHelperClass
{
protected:
    static void SetUpTestSuite()
    {
        tests::initApplication();
    }

    void SetUp() override
    {
        createTestDoc();
    }

    void TearDown() override
    {}
};

TEST_F(GeometryTest, constructorErrorTranslation)
{
    Base::PyGILStateLocker lock;
    const Base::ScopeGuard clearError([] { PyErr_Clear(); });
    Py::Object module(PyImport_ImportModule("Part"), true);
    ASSERT_NE(module.ptr(), nullptr);
    struct NoMessageFailure: Standard_Failure
    {
#if OCC_VERSION_HEX >= 0x080000
        // OCCT 8 reports the message through std::exception::what().
        const char* what() const noexcept override { return nullptr; }
#else
        Standard_CString GetMessageString() const override { return nullptr; }
#endif
    };
    const auto checkError = [](auto&& raise, PyObject* expected) {
        int result = 0;
        try {
            raise();
        }
        catch (...) {
            result = Part::translateConstructorException();
        }
        EXPECT_EQ(result, -1);
        EXPECT_TRUE(PyErr_ExceptionMatches(expected));
        PyErr_Clear();
    };
    checkError([] { throw Standard_Failure("OCC error"); }, Part::PartExceptionOCCError);
    checkError([] { throw NoMessageFailure(); }, Part::PartExceptionOCCError);
    checkError([] { throw Base::RuntimeError("FreeCAD error"); }, PyExc_RuntimeError);
    checkError([] { throw std::runtime_error("C++ error"); }, PyExc_RuntimeError);
    checkError([] { throw 42; }, PyExc_RuntimeError);
    PyErr_SetString(PyExc_ValueError, "pending constructor argument error");
    checkError([] { throw Standard_Failure("OCC error"); }, PyExc_ValueError);
}

TEST_F(GeometryTest, testTrimBSpline)
{
    // Arrange
    // create arbitrary B-splines periodic and non-periodic, with arbitrary knots
    // NOTE: Avoid B-spline with typical knots like those ranging from [0,1] or [-1,1]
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
    Part::GeomBSplineCurve nonPeriodicBSpline1(
        poles,
        weights,
        knotsNonPeriodic,
        multiplicitiesNonPeriodic,
        degree,
        false
    );
    Part::GeomBSplineCurve nonPeriodicBSpline2(
        poles,
        weights,
        knotsNonPeriodic,
        multiplicitiesNonPeriodic,
        degree,
        false
    );
    std::vector<double> knotsPeriodic = {0.0, 0.3, 1.0, 1.5, 1.8, 2.0};
    double period = knotsPeriodic.back() - knotsPeriodic.front();
    std::vector<int> multiplicitiesPeriodic(6, 1);
    Part::GeomBSplineCurve
        periodicBSpline1(poles, weights, knotsPeriodic, multiplicitiesPeriodic, degree, true);
    Part::GeomBSplineCurve
        periodicBSpline2(poles, weights, knotsPeriodic, multiplicitiesPeriodic, degree, true);
    // NOTE: These should be within the knot range, with param1 < param2
    double param1 = 0.5, param2 = 1.4;
    // TODO: Decide what to do if params are outside the range

    // Act
    periodicBSpline1.Trim(param1, param2);
    periodicBSpline2.Trim(param2, param1);
    nonPeriodicBSpline1.Trim(param1, param2);
    // TODO: What happens when a non-periodic B-spline is trimmed this way?
    nonPeriodicBSpline2.Trim(param2, param1);

    // Assert
    EXPECT_DOUBLE_EQ(periodicBSpline1.getFirstParameter(), param1);
    EXPECT_DOUBLE_EQ(periodicBSpline1.getLastParameter(), param2);
    EXPECT_DOUBLE_EQ(periodicBSpline2.getFirstParameter(), param2);
    EXPECT_DOUBLE_EQ(periodicBSpline2.getLastParameter(), param1 + period);
    EXPECT_DOUBLE_EQ(nonPeriodicBSpline1.getFirstParameter(), param1);
    EXPECT_DOUBLE_EQ(nonPeriodicBSpline1.getLastParameter(), param2);
}

namespace
{
class NullGeom2dCurve: public Part::Geom2dCurve
{
public:
    const Handle(Geom2d_Geometry) & handle() const override
    {
        return nullCurve;
    }
    Part::Geometry2d* clone() const override
    {
        return nullptr;
    }

private:
    Handle(Geom2d_Geometry) nullCurve;
};
}  // namespace

TEST_F(GeometryTest, ClosestParameterCircleArcEndpoints)
{
    constexpr double pi = std::numbers::pi;
    const Base::Vector2d point(10.0, -5.0);

    Part::Geom2dArcOfCircle arc;
    arc.setRadius(10.0);
    arc.setRange(0.0, 1.5 * pi);

    double parameter = -1.0;
    ASSERT_TRUE(arc.closestParameter(point, parameter));
    EXPECT_NEAR(parameter, 0.0, 1e-7);

    ASSERT_TRUE(arc.closestParameter(Base::Vector2d(5.0, -10.0), parameter));
    EXPECT_NEAR(parameter, 1.5 * pi, 1e-7);

    Part::Geom2dArcOfCircle quarter;
    quarter.setRadius(10.0);
    quarter.setRange(0.0, 0.5 * pi);

    parameter = -1.0;
    ASSERT_TRUE(quarter.closestParameter(point, parameter));
    EXPECT_NEAR(parameter, 0.0, 1e-7);

    ASSERT_TRUE(quarter.closestParameter(Base::Vector2d(-5.0, 10.0), parameter));
    EXPECT_NEAR(parameter, 0.5 * pi, 1e-7);
}

TEST_F(GeometryTest, ClosestParameterCircleArcInterior)
{
    constexpr double pi = std::numbers::pi;
    Part::Geom2dArcOfCircle arc;
    arc.setRadius(10.0);
    arc.setRange(0.0, 1.5 * pi);

    double parameter = -1.0;
    ASSERT_TRUE(arc.closestParameter(Base::Vector2d(10.0, 10.0), parameter));
    EXPECT_NEAR(parameter, 0.25 * pi, 1e-7);
    ASSERT_TRUE(arc.closestParameter(Base::Vector2d(0.0, 10.0), parameter));
    EXPECT_NEAR(parameter, 0.5 * pi, 1e-7);
}

TEST_F(GeometryTest, ClosestParameterOpenBSpline)
{
    Part::Geom2dBSplineCurve spline;

    double parameter = -1.0;
    ASSERT_TRUE(spline.closestParameter(Base::Vector2d(0.5, 1.0), parameter));
    EXPECT_NEAR(parameter, 0.5, 1e-7);
    ASSERT_TRUE(spline.closestParameter(Base::Vector2d(-1.0, 1.0), parameter));
    EXPECT_NEAR(parameter, 0.0, 1e-7);
    ASSERT_TRUE(spline.closestParameter(Base::Vector2d(2.0, 1.0), parameter));
    EXPECT_NEAR(parameter, 1.0, 1e-7);
}

TEST_F(GeometryTest, ClosestParameterClosedBezierCorner)
{
    TColgp_Array1OfPnt2d poles(1, 4);
    poles.SetValue(1, gp_Pnt2d(0.0, 0.0));
    poles.SetValue(2, gp_Pnt2d(1.0, 1.0));
    poles.SetValue(3, gp_Pnt2d(1.0, -1.0));
    poles.SetValue(4, gp_Pnt2d(0.0, 0.0));
    Part::Geom2dBezierCurve curve(new Geom2d_BezierCurve(poles));

    double parameter = -1.0;
    ASSERT_TRUE(curve.closestParameter(Base::Vector2d(-1.0, 0.0), parameter));
    EXPECT_TRUE(std::abs(parameter) < 1e-7 || std::abs(parameter - 1.0) < 1e-7);
}

TEST_F(GeometryTest, ClosestParameterUnboundedAndClosed)
{
    Part::Geom2dLine line(Base::Vector2d(1.0, 2.0), Base::Vector2d(3.0, 4.0));
    double parameter = -1.0;
    ASSERT_TRUE(line.closestParameter(Base::Vector2d(4.0, 6.0), parameter));
    EXPECT_NEAR(parameter, 5.0, 1e-7);

    Part::Geom2dCircle circle;
    circle.setRadius(10.0);
    const Base::Vector2d point(10.0, -5.0);
    ASSERT_TRUE(circle.closestParameter(point, parameter));
    const Base::Vector2d foot = circle.pointAtParameter(parameter);
    const double scale = 10.0 / std::sqrt(125.0);
    EXPECT_NEAR(foot.x, point.x * scale, 1e-7);
    EXPECT_NEAR(foot.y, point.y * scale, 1e-7);
}

TEST_F(GeometryTest, ClosestParameterNullCurve)
{
    NullGeom2dCurve curve;
    double parameter = 42.0;
    EXPECT_FALSE(curve.closestParameter(Base::Vector2d(1.0, 2.0), parameter));
    EXPECT_DOUBLE_EQ(parameter, 42.0);
}

namespace
{
// OCCT offsets own copies of the basis curves. Each copy shares its original's lifetime token.
template<typename Curve>
struct TrackedCurve: Curve
{
    using Curve::Curve;
    std::shared_ptr<int> lifetime = std::make_shared<int>();

    Handle(Geom_Geometry) Copy() const override
    {
        return new TrackedCurve(*this);
    }
};
/// A quarter circle around the origin and a straight line on the X axis. They meet at (10, 0).
struct FilletCorner
{
    Handle(TrackedCurve<Geom_Circle>) circle = new TrackedCurve<Geom_Circle>(
        gp_Ax2(gp::Origin(), gp::DZ()),
        10.0
    );
    Handle(TrackedCurve<Geom_Line>) straight = new TrackedCurve<Geom_Line>(
        gp_Pnt(10, 0, 0),
        gp_Dir(-1, 0, 0)
    );
    Part::GeomArcOfCircle arc;
    Part::GeomLineSegment line;
    int pos1 = 0;
    int pos2 = 0;

    FilletCorner()
    {
        arc.setHandle(new Geom_TrimmedCurve(circle, 0.0, std::numbers::pi / 2));
        line.setHandle(new Geom_TrimmedCurve(straight, 0.0, 10.0));
    }

    std::unique_ptr<Part::GeomArcOfCircle> fillet(double radius)
    {
        bool reverse = false;
        Base::Vector3d corner;
        return std::unique_ptr<Part::GeomArcOfCircle>(Part::createFilletGeometry(
            &arc,
            &line,
            Base::Vector3d(6, 8, 0),
            Base::Vector3d(5, 0, 0),
            radius,
            pos1,
            pos2,
            reverse,
            corner
        ));
    }
};
}  // namespace

TEST_F(GeometryTest, FailedFilletReleasesBothOffsetCurves)
{
    FilletCorner corner;
    const auto circleCount = corner.circle->lifetime.use_count();
    const auto lineCount = corner.straight->lifetime.use_count();

    // The inward offset of the quarter circle has radius 1, while the offset line is at y = -9.
    ASSERT_EQ(corner.fillet(9.0), nullptr);

    EXPECT_EQ(corner.pos1, 1);
    EXPECT_EQ(corner.pos2, 1);
    EXPECT_EQ(corner.circle->lifetime.use_count(), circleCount);
    EXPECT_EQ(corner.straight->lifetime.use_count(), lineCount);
}

TEST_F(GeometryTest, FilletReleasesBothOffsetCurves)
{
    FilletCorner corner;
    const auto circleCount = corner.circle->lifetime.use_count();
    const auto lineCount = corner.straight->lifetime.use_count();

    const auto fillet = corner.fillet(1.0);

    // The centre is 1 away from the line and 9 away from the centre of the quarter circle.
    ASSERT_NE(fillet, nullptr);
    EXPECT_NEAR(fillet->getRadius(), 1.0, 1e-9);
    EXPECT_NEAR(fillet->getCenter().x, std::sqrt(80.0), 1e-6);
    EXPECT_NEAR(fillet->getCenter().y, 1.0, 1e-6);
    EXPECT_EQ(corner.circle->lifetime.use_count(), circleCount);
    EXPECT_EQ(corner.straight->lifetime.use_count(), lineCount);
}

TEST_F(GeometryTest, ClosestParameterOffsetArcEndpoints2d)
{
    constexpr double pi = std::numbers::pi;
    const Base::Vector2d point(10.0, -5.0);

    Part::Geom2dArcOfCircle arc;
    arc.setRadius(10.0);
    arc.setRange(0.0, 1.5 * pi);
    Part::Geom2dOffsetCurve offset(
        Handle(Geom2d_Curve)::DownCast(arc.handle()),
        0.5
    );

    double parameter = -1.0;
    ASSERT_TRUE(offset.closestParameter(point, parameter));
    EXPECT_NEAR(parameter, 0.0, 1e-7);

    ASSERT_TRUE(offset.closestParameter(Base::Vector2d(5.0, -10.0), parameter));
    EXPECT_NEAR(parameter, 1.5 * pi, 1e-7);

    Part::Geom2dArcOfCircle quarter;
    quarter.setRadius(10.0);
    quarter.setRange(0.0, 0.5 * pi);
    Part::Geom2dOffsetCurve quarterOffset(
        Handle(Geom2d_Curve)::DownCast(quarter.handle()),
        0.5
    );

    parameter = -1.0;
    ASSERT_TRUE(quarterOffset.closestParameter(point, parameter));
    EXPECT_NEAR(parameter, 0.0, 1e-7);

    ASSERT_TRUE(quarterOffset.closestParameter(Base::Vector2d(-5.0, 10.0), parameter));
    EXPECT_NEAR(parameter, 0.5 * pi, 1e-7);

    EXPECT_NEAR(
        Part::closestParameterOnCurve(
            Handle(Geom2d_Curve)::DownCast(quarterOffset.handle()),
            point
        ),
        0.0,
        1e-7
    );
}

TEST_F(GeometryTest, ClosestParameterOffsetArcEndpoints3d)
{
    constexpr double pi = std::numbers::pi;
    const Base::Vector3d point(10.0, -5.0, 0.0);
    const gp_Dir normal(0.0, 0.0, 1.0);

    Part::GeomArcOfCircle arc;
    arc.setRadius(10.0);
    arc.setRange(0.0, 1.5 * pi, false);
    Part::GeomOffsetCurve offset(
        Handle(Geom_Curve)::DownCast(arc.handle()),
        0.5,
        normal
    );

    double parameter = -1.0;
    ASSERT_TRUE(offset.closestParameter(point, parameter));
    EXPECT_NEAR(parameter, 0.0, 1e-7);

    ASSERT_TRUE(offset.closestParameter(Base::Vector3d(5.0, -10.0, 0.0), parameter));
    EXPECT_NEAR(parameter, 1.5 * pi, 1e-7);

    Part::GeomArcOfCircle quarter;
    quarter.setRadius(10.0);
    quarter.setRange(0.0, 0.5 * pi, false);
    Part::GeomOffsetCurve quarterOffset(
        Handle(Geom_Curve)::DownCast(quarter.handle()),
        0.5,
        normal
    );

    parameter = -1.0;
    ASSERT_TRUE(quarterOffset.closestParameter(point, parameter));
    EXPECT_NEAR(parameter, 0.0, 1e-7);

    ASSERT_TRUE(quarterOffset.closestParameter(Base::Vector3d(-5.0, 10.0, 0.0), parameter));
    EXPECT_NEAR(parameter, 0.5 * pi, 1e-7);
}

TEST_F(GeometryTest, ClosestParameterOffsetBSplineEndpoints2d)
{
    Part::Geom2dBSplineCurve spline;
    Part::Geom2dOffsetCurve offset(
        Handle(Geom2d_Curve)::DownCast(spline.handle()),
        0.5
    );

    double parameter = -1.0;
    ASSERT_TRUE(offset.closestParameter(Base::Vector2d(-1.0, 1.0), parameter));
    EXPECT_NEAR(parameter, 0.0, 1e-7);
    ASSERT_TRUE(offset.closestParameter(Base::Vector2d(2.0, 1.0), parameter));
    EXPECT_NEAR(parameter, 1.0, 1e-7);
    ASSERT_TRUE(offset.closestParameter(Base::Vector2d(0.5, 1.0), parameter));
    EXPECT_NEAR(parameter, 0.5, 1e-7);
}

TEST_F(GeometryTest, ClosestParameterOffsetBSplineEndpoints3d)
{
    Part::GeomBSplineCurve spline;
    Part::GeomOffsetCurve offset(
        Handle(Geom_Curve)::DownCast(spline.handle()),
        0.5,
        gp_Dir(0.0, 0.0, 1.0)
    );

    double parameter = -1.0;
    ASSERT_TRUE(offset.closestParameter(Base::Vector3d(-1.0, 1.0, 0.0), parameter));
    EXPECT_NEAR(parameter, 0.0, 1e-7);
    ASSERT_TRUE(offset.closestParameter(Base::Vector3d(2.0, 1.0, 0.0), parameter));
    EXPECT_NEAR(parameter, 1.0, 1e-7);
    ASSERT_TRUE(offset.closestParameter(Base::Vector3d(0.5, 1.0, 0.0), parameter));
    EXPECT_NEAR(parameter, 0.5, 1e-7);
}

TEST_F(GeometryTest, ClosestParameterOffsetUnboundedAndPeriodic)
{
    Part::Geom2dLine line2d(Base::Vector2d(1.0, 2.0), Base::Vector2d(3.0, 4.0));
    Part::Geom2dOffsetCurve lineOffset2d(
        Handle(Geom2d_Curve)::DownCast(line2d.handle()),
        0.5
    );
    double parameter = -1.0;
    ASSERT_TRUE(lineOffset2d.closestParameter(Base::Vector2d(4.0, 6.0), parameter));
    EXPECT_NEAR(parameter, 5.0, 1e-7);

    Part::GeomLine line3d(Base::Vector3d(1.0, 2.0, 0.0), Base::Vector3d(3.0, 4.0, 0.0));
    Part::GeomOffsetCurve lineOffset3d(
        Handle(Geom_Curve)::DownCast(line3d.handle()),
        0.5,
        gp_Dir(0.0, 0.0, 1.0)
    );
    ASSERT_TRUE(lineOffset3d.closestParameter(Base::Vector3d(4.0, 6.0, 0.0), parameter));
    EXPECT_NEAR(parameter, 5.0, 1e-7);

    const Base::Vector2d point2d(10.0, -5.0);
    Part::Geom2dCircle circle2d;
    circle2d.setRadius(10.0);
    Part::Geom2dOffsetCurve circleOffset2d(
        Handle(Geom2d_Curve)::DownCast(circle2d.handle()),
        0.5
    );
    ASSERT_TRUE(circleOffset2d.closestParameter(point2d, parameter));
    const Base::Vector2d foot2d = circleOffset2d.pointAtParameter(parameter);
    const double scale = 10.5 / std::sqrt(125.0);
    EXPECT_NEAR(foot2d.x, point2d.x * scale, 1e-7);
    EXPECT_NEAR(foot2d.y, point2d.y * scale, 1e-7);

    const Base::Vector3d point3d(10.0, -5.0, 0.0);
    Part::GeomCircle circle3d;
    circle3d.setRadius(10.0);
    Part::GeomOffsetCurve circleOffset3d(
        Handle(Geom_Curve)::DownCast(circle3d.handle()),
        0.5,
        gp_Dir(0.0, 0.0, 1.0)
    );
    ASSERT_TRUE(circleOffset3d.closestParameter(point3d, parameter));
    const Base::Vector3d foot3d = circleOffset3d.pointAtParameter(parameter);
    EXPECT_NEAR(foot3d.x, point3d.x * scale, 1e-7);
    EXPECT_NEAR(foot3d.y, point3d.y * scale, 1e-7);
    EXPECT_NEAR(foot3d.z, 0.0, 1e-7);
}

namespace
{
bool hasIntersectionNear(
    const std::vector<std::pair<Base::Vector3d, Base::Vector3d>>& points,
    const Base::Vector3d& expected,
    double tol = 1e-6
)
{
    return std::any_of(points.begin(), points.end(), [&](const auto& pair) {
        return (pair.first - expected).Length() < tol && (pair.second - expected).Length() < tol;
    });
}
}  // namespace

TEST_F(GeometryTest, IntersectOffsetArcSharedEndpoint)
{
    constexpr double pi = std::numbers::pi;
    const gp_Dir normal(0.0, 0.0, 1.0);

    Part::GeomArcOfCircle arc;
    arc.setRadius(10.0);
    arc.setRange(0.0, 0.5 * pi, false);

    Part::GeomOffsetCurve offset(Handle(Geom_Curve)::DownCast(arc.handle()), 0.5, normal);
    const Base::Vector3d pStart = offset.value(offset.getFirstParameter());
    const Base::Vector3d pEnd = offset.value(offset.getLastParameter());
    ASSERT_NEAR(pStart.x, 10.5, 1e-7);
    ASSERT_NEAR(pStart.y, 0.0, 1e-7);
    ASSERT_NEAR(pEnd.x, 0.0, 1e-7);
    ASSERT_NEAR(pEnd.y, 10.5, 1e-7);

    // Start-to-start touching only at the start endpoint.
    Part::GeomLineSegment startSeg;
    startSeg.setPoints(pStart, pStart + Base::Vector3d(0.0, -5.0, 0.0));
    std::vector<std::pair<Base::Vector3d, Base::Vector3d>> points;
    EXPECT_TRUE(offset.intersect(&startSeg, points));
    EXPECT_TRUE(hasIntersectionNear(points, pStart));

    points.clear();
    EXPECT_TRUE(startSeg.intersect(&offset, points));
    EXPECT_TRUE(hasIntersectionNear(points, pStart));

    // Start-to-end touching at the offset start endpoint.
    Part::GeomLineSegment toStartSeg;
    toStartSeg.setPoints(pStart + Base::Vector3d(0.0, -5.0, 0.0), pStart);
    points.clear();
    EXPECT_TRUE(offset.intersect(&toStartSeg, points));
    EXPECT_TRUE(hasIntersectionNear(points, pStart));

    // End-to-start touching only at the end endpoint.
    Part::GeomLineSegment endSeg;
    endSeg.setPoints(pEnd, pEnd + Base::Vector3d(-5.0, 0.0, 0.0));
    points.clear();
    EXPECT_TRUE(offset.intersect(&endSeg, points));
    EXPECT_TRUE(hasIntersectionNear(points, pEnd));

    // End-to-end touching at the offset end endpoint.
    Part::GeomLineSegment toEndSeg;
    toEndSeg.setPoints(pEnd + Base::Vector3d(-5.0, 0.0, 0.0), pEnd);
    points.clear();
    EXPECT_TRUE(offset.intersect(&toEndSeg, points));
    EXPECT_TRUE(hasIntersectionNear(points, pEnd));

    // Angled line segment leaving the offset arc start point.
    Part::GeomLineSegment angledSeg;
    angledSeg.setPoints(pStart, pStart + Base::Vector3d(5.0, -5.0, 0.0));
    points.clear();
    EXPECT_TRUE(offset.intersect(&angledSeg, points));
    EXPECT_TRUE(hasIntersectionNear(points, pStart));

    // Nested offset of an arc still has finite endpoints.
    Part::GeomOffsetCurve nestedOffset(Handle(Geom_Curve)::DownCast(offset.handle()), 0.5, normal);
    const Base::Vector3d nestedStart = nestedOffset.value(nestedOffset.getFirstParameter());
    ASSERT_NEAR(nestedStart.x, 11.0, 1e-7);
    ASSERT_NEAR(nestedStart.y, 0.0, 1e-7);
    Part::GeomLineSegment nestedSeg;
    nestedSeg.setPoints(nestedStart, nestedStart + Base::Vector3d(0.0, -5.0, 0.0));
    points.clear();
    EXPECT_TRUE(nestedOffset.intersect(&nestedSeg, points));
    EXPECT_TRUE(hasIntersectionNear(points, nestedStart));

    // Disjoint segment returns false and leaves any pre-existing entries intact.
    Part::GeomLineSegment disjointSeg;
    disjointSeg.setPoints(Base::Vector3d(20.0, 0.0, 0.0), Base::Vector3d(20.0, -5.0, 0.0));
    points.clear();
    EXPECT_FALSE(offset.intersect(&disjointSeg, points));
    EXPECT_TRUE(points.empty());

    points.emplace_back(Base::Vector3d(1.0, 2.0, 3.0), Base::Vector3d(1.0, 2.0, 3.0));
    EXPECT_FALSE(offset.intersect(&disjointSeg, points));
    EXPECT_EQ(points.size(), 1U);
}

TEST_F(GeometryTest, IntersectOffsetOpenBSplineSharedEndpoint)
{
    const gp_Dir normal(0.0, 0.0, 1.0);
    const std::vector<Base::Vector3d> poles {
        Base::Vector3d(0.0, 0.0, 0.0),
        Base::Vector3d(3.0, 2.0, 0.0),
        Base::Vector3d(7.0, 2.0, 0.0),
        Base::Vector3d(10.0, 0.0, 0.0),
    };
    const std::vector<double> weights(poles.size(), 1.0);
    const std::vector<double> knots {0.0, 1.0};
    const std::vector<int> multiplicities {4, 4};
    Part::GeomBSplineCurve spline(poles, weights, knots, multiplicities, 3, false);

    Part::GeomOffsetCurve offset(Handle(Geom_Curve)::DownCast(spline.handle()), 0.5, normal);
    const Base::Vector3d pStart = offset.value(offset.getFirstParameter());
    const Base::Vector3d pEnd = offset.value(offset.getLastParameter());
    Base::Vector3d tStart;
    Base::Vector3d tEnd;
    ASSERT_TRUE(offset.tangent(offset.getFirstParameter(), tStart));
    ASSERT_TRUE(offset.tangent(offset.getLastParameter(), tEnd));

    Part::GeomLineSegment startSeg;
    startSeg.setPoints(pStart, pStart - 5.0 * tStart);
    std::vector<std::pair<Base::Vector3d, Base::Vector3d>> points;
    EXPECT_TRUE(offset.intersect(&startSeg, points));
    EXPECT_TRUE(hasIntersectionNear(points, pStart));

    points.clear();
    EXPECT_TRUE(startSeg.intersect(&offset, points));
    EXPECT_TRUE(hasIntersectionNear(points, pStart));

    Part::GeomLineSegment endSeg;
    endSeg.setPoints(pEnd, pEnd + 5.0 * tEnd);
    points.clear();
    EXPECT_TRUE(offset.intersect(&endSeg, points));
    EXPECT_TRUE(hasIntersectionNear(points, pEnd));

    points.clear();
    EXPECT_TRUE(endSeg.intersect(&offset, points));
    EXPECT_TRUE(hasIntersectionNear(points, pEnd));

    // Offset of a linear open B-spline touching a collinear segment at its start endpoint.
    Part::GeomBSplineCurve linearSpline;
    Part::GeomOffsetCurve linearOffset(
        Handle(Geom_Curve)::DownCast(linearSpline.handle()),
        0.5,
        normal
    );
    const Base::Vector3d linStart = linearOffset.value(linearOffset.getFirstParameter());
    Part::GeomLineSegment linSeg;
    linSeg.setPoints(linStart, linStart + Base::Vector3d(-5.0, 0.0, 0.0));
    points.clear();
    EXPECT_TRUE(linearOffset.intersect(&linSeg, points));
    EXPECT_TRUE(hasIntersectionNear(points, linStart));

    // Disjoint segment returns false.
    Part::GeomLineSegment disjointSeg;
    disjointSeg.setPoints(Base::Vector3d(0.0, 10.0, 0.0), Base::Vector3d(10.0, 10.0, 0.0));
    points.clear();
    EXPECT_FALSE(offset.intersect(&disjointSeg, points));
    EXPECT_TRUE(points.empty());
}

TEST_F(GeometryTest, IntersectBoundedCurveSharedEndpointWhenExtremaMisses)
{
    constexpr double pi = std::numbers::pi;
    const gp_Dir normal(0.0, 0.0, 1.0);

    // Bounded arc meeting an angled segment only at its start or end point:
    // OCCT extrema finds nothing, so the early return must preserve the endpoint match.
    Part::GeomArcOfCircle arc;
    arc.setRadius(10.5);
    arc.setRange(0.0, 0.5 * pi, false);

    Part::GeomLineSegment startAngled;
    startAngled.setPoints(Base::Vector3d(10.5, 0.0, 0.0), Base::Vector3d(15.5, -5.0, 0.0));
    std::vector<std::pair<Base::Vector3d, Base::Vector3d>> points;
    EXPECT_TRUE(arc.intersect(&startAngled, points));
    EXPECT_TRUE(hasIntersectionNear(points, Base::Vector3d(10.5, 0.0, 0.0)));

    Part::GeomLineSegment endAngled;
    endAngled.setPoints(Base::Vector3d(0.0, 10.5, 0.0), Base::Vector3d(-5.0, 15.5, 0.0));
    points.clear();
    EXPECT_TRUE(arc.intersect(&endAngled, points));
    EXPECT_TRUE(hasIntersectionNear(points, Base::Vector3d(0.0, 10.5, 0.0)));

    // Offsets of unbounded or periodic curves have no finite endpoints and still intersect normally.
    Part::GeomLine infLine(Base::Vector3d(0.0, 0.0, 0.0), Base::Vector3d(1.0, 0.0, 0.0));
    Part::GeomOffsetCurve lineOffset(Handle(Geom_Curve)::DownCast(infLine.handle()), 0.5, normal);
    Part::GeomLineSegment crossSeg;
    crossSeg.setPoints(Base::Vector3d(2.0, -3.0, 0.0), Base::Vector3d(2.0, 3.0, 0.0));
    points.clear();
    EXPECT_TRUE(lineOffset.intersect(&crossSeg, points));
    EXPECT_TRUE(hasIntersectionNear(points, Base::Vector3d(2.0, -0.5, 0.0)));

    points.clear();
    EXPECT_TRUE(crossSeg.intersect(&lineOffset, points));
    EXPECT_TRUE(hasIntersectionNear(points, Base::Vector3d(2.0, -0.5, 0.0)));

    Part::GeomCircle circle;
    circle.setRadius(10.0);
    Part::GeomOffsetCurve circleOffset(Handle(Geom_Curve)::DownCast(circle.handle()), 0.5, normal);
    Part::GeomLineSegment radialSeg;
    radialSeg.setPoints(Base::Vector3d(0.0, 0.0, 0.0), Base::Vector3d(15.0, 0.0, 0.0));
    points.clear();
    EXPECT_TRUE(circleOffset.intersect(&radialSeg, points));
    EXPECT_TRUE(hasIntersectionNear(points, Base::Vector3d(10.5, 0.0, 0.0)));

    // Degenerate offset curve (tangent parallel to offset direction) raises CADKernelError cleanly.
    Part::GeomLineSegment verticalSeg;
    verticalSeg.setPoints(Base::Vector3d(0.0, 0.0, 0.0), Base::Vector3d(0.0, 0.0, 10.0));
    Part::GeomOffsetCurve degenerateOffset(
        Handle(Geom_Curve)::DownCast(verticalSeg.handle()),
        0.5,
        normal
    );
    points.clear();
    EXPECT_THROW(degenerateOffset.intersect(&crossSeg, points), Base::CADKernelError);
}

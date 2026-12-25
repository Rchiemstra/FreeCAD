// SPDX-License-Identifier: LGPL-2.1-or-later

#include <gtest/gtest.h>

#include <boost/core/ignore_unused.hpp>
#include <numbers>
#include <stdexcept>
#include "Mod/Part/App/Geometry.h"
#include "Mod/Part/App/Geometry2d.h"
#include "Mod/Part/App/OCCConstructorError.h"
#include <Base/Interpreter.h>
#include <Base/Tools.h>
#include <src/App/InitApplication.h>
#include <BRepBuilderAPI_MakeVertex.hxx>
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
        Standard_CString GetMessageString() const override { return nullptr; }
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

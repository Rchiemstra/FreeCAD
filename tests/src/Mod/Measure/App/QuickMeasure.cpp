// SPDX-License-Identifier: LGPL-2.1-or-later

#include <src/App/InitApplication.h>
#include <App/Document.h>
#include <Mod/Measure/App/Measurement.h>
#include <Mod/Measure/App/MassPropertiesResult.h>
#include <Mod/Part/App/PartFeature.h>

#include <BRepBuilderAPI_MakeEdge.hxx>
#include <BRepBuilderAPI_MakeFace.hxx>
#include <BRepBuilderAPI_MakeWire.hxx>
#include <BRepPrimAPI_MakeCylinder.hxx>
#include <gp_Ax2.hxx>
#include <gp_Circ.hxx>
#include <gp_Dir.hxx>
#include <gp_Pln.hxx>
#include <gp_Pnt.hxx>
#include <Precision.hxx>
#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <utility>

class QuickMeasureTest: public ::testing::Test
{
protected:
    static void SetUpTestSuite()
    {
        tests::initApplication();
    }

    void SetUp() override
    {
        document = App::GetApplication().newDocument("QuickMeasure");
    }

    void TearDown() override
    {
        App::GetApplication().closeDocument(document->getName());
    }

    Part::Feature* makeDisc(const char* name, const gp_Pnt& center) const
    {
        gp_Circ circle(gp_Ax2(center, gp_Dir(0.0, 0.0, 1.0)), 5.0);
        TopoDS_Edge edge = BRepBuilderAPI_MakeEdge(circle).Edge();
        TopoDS_Wire wire = BRepBuilderAPI_MakeWire(edge).Wire();

        auto feature = document->addObject<Part::Feature>(name);
        feature->Shape.setValue(BRepBuilderAPI_MakeFace(wire).Face());
        return feature;
    }

    Part::Feature* makePlane(const char* name, double z) const
    {
        gp_Pln plane(gp_Pnt(0.0, 0.0, z), gp_Dir(0.0, 0.0, 1.0));

        auto feature = document->addObject<Part::Feature>(name);
        feature->Shape.setValue(BRepBuilderAPI_MakeFace(plane, -5.0, 5.0, -5.0, 5.0).Face());
        return feature;
    }

    std::pair<Part::Feature*, Part::Feature*> makeCylinders() const
    {
        const gp_Ax2 axis(gp_Pnt(3.0, -4.0, 5.0), gp_Dir(0.0, 0.0, 1.0));
        auto cylinder = document->addObject<Part::Feature>("Cylinder");
        cylinder->Shape.setValue(BRepPrimAPI_MakeCylinder(axis, 10.0, 20.0).Shape());
        auto nurbs = document->addObject<Part::Feature>("NurbsCylinder");
        nurbs->Shape.setValue(cylinder->Shape.getShape().toNurbs());
        return {cylinder, nurbs};
    }

private:
    App::Document* document {};
};

// NOLINTBEGIN(readability-magic-numbers)
TEST_F(QuickMeasureTest, SingleDiscKeepsDiscType)
{
    Measure::Measurement measurement;
    measurement.addReference3D(makeDisc("Disc", gp_Pnt(0.0, 0.0, 0.0)), "Face1");

    EXPECT_EQ(measurement.getType(), Measure::MeasureType::Disc);
}

TEST_F(QuickMeasureTest, ParallelDiscsHaveNominalDistance)
{
    Measure::Measurement measurement;
    measurement.addReference3D(makeDisc("Disc1", gp_Pnt(0.0, 0.0, 0.0)), "Face1");
    measurement.addReference3D(makeDisc("Disc2", gp_Pnt(3.0, 0.0, 7.5)), "Face1");

    EXPECT_EQ(measurement.getType(), Measure::MeasureType::TwoDiscs);
    EXPECT_NEAR(measurement.planePlaneDistance(), 7.5, Precision::Confusion());
    EXPECT_NEAR(measurement.discAxisDistance(), 3.0, Precision::Confusion());
}

TEST_F(QuickMeasureTest, ParallelDiscAndPlaneHaveNominalDistance)
{
    Measure::Measurement measurement;
    measurement.addReference3D(makeDisc("Disc", gp_Pnt(0.0, 0.0, 2.0)), "Face1");
    measurement.addReference3D(makePlane("Plane", 10.0), "Face1");

    EXPECT_EQ(measurement.getType(), Measure::MeasureType::TwoPlanes);
    EXPECT_NEAR(measurement.planePlaneDistance(), 8.0, Precision::Confusion());
}

namespace
{
void expectClose(double actual, double expected)
{
    EXPECT_NEAR(actual, expected, std::max(std::abs(expected) * 1.0e-6, 1.0e-9));
}

void expectClose(const Base::Vector3d& actual, const Base::Vector3d& expected)
{
    expectClose(actual.x, expected.x);
    expectClose(actual.y, expected.y);
    expectClose(actual.z, expected.z);
}
}  // namespace

TEST_F(QuickMeasureTest, NurbsCylinderVolumeAndCenter)
{
    const auto [cylinder, nurbs] = makeCylinders();
    Measure::Measurement analytic;
    Measure::Measurement converted;
    analytic.addReference3D(cylinder, "");
    converted.addReference3D(nurbs, "");

    ASSERT_EQ(analytic.getType(), Measure::MeasureType::Volumes);
    ASSERT_EQ(converted.getType(), Measure::MeasureType::Volumes);
    EXPECT_NEAR(analytic.volume(), 2000.0 * std::acos(-1.0), 0.01);
    expectClose(converted.volume(), analytic.volume());
    expectClose(analytic.massCenter(), Base::Vector3d(3.0, -4.0, 15.0));
    expectClose(converted.massCenter(), analytic.massCenter());
}

TEST_F(QuickMeasureTest, NurbsCylinderMassProperties)
{
    const auto [cylinder, nurbs] = makeCylinders();
    const auto analytic
        = CalculateMassProperties({{cylinder, {}, {}}}, MassPropertiesMode::CenterOfGravity, nullptr);
    const auto converted
        = CalculateMassProperties({{nurbs, {}, {}}}, MassPropertiesMode::CenterOfGravity, nullptr);

    EXPECT_NEAR(analytic.volume.getValue(), 2000.0 * std::acos(-1.0), 0.01);
    EXPECT_GT(analytic.mass.getValue(), 0.0);
    expectClose(converted.volume.getValue(), analytic.volume.getValue());
    expectClose(converted.mass.getValue(), analytic.mass.getValue());
    expectClose(analytic.cog, Base::Vector3d(3.0, -4.0, 15.0));
    expectClose(analytic.cov, Base::Vector3d(3.0, -4.0, 15.0));
    expectClose(converted.cog, analytic.cog);
    expectClose(converted.cov, analytic.cov);
    expectClose(converted.inertiaJo, analytic.inertiaJo);
    expectClose(converted.inertiaJCross, analytic.inertiaJCross);
}
// NOLINTEND(readability-magic-numbers)

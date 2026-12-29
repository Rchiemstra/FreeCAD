// SPDX-License-Identifier: LGPL-2.1-or-later

#include <gtest/gtest.h>

#include <BRepBndLib.hxx>
#include <BRepBuilderAPI_MakeFace.hxx>
#include <BRepPrimAPI_MakeBox.hxx>
#include <Bnd_Box.hxx>
#include <gp_Pln.hxx>

#include <Mod/CAM/App/Area.h>

// NOLINTBEGIN(cppcoreguidelines-*,readability-*)
namespace
{

double sectionZ(Path::Area& section)
{
    Bnd_Box bounds;
    BRepBndLib::Add(section.getShape(), bounds, Standard_False);
    bounds.SetGap(0.0);
    Standard_Real xMin = 0.0, yMin = 0.0, zMin = 0.0, xMax = 0.0, yMax = 0.0, zMax = 0.0;
    bounds.Get(xMin, yMin, zMin, xMax, yMax, zMax);
    EXPECT_NEAR(zMin, zMax, 1e-5);
    return 0.5 * (zMin + zMax);
}

Path::Area makeBoxArea(double sizeZ = 10.0)
{
    Path::Area area;
    area.add(BRepPrimAPI_MakeBox(10.0, 10.0, sizeZ).Shape());
    return area;
}

}  // namespace

TEST(AreaTest, makeSectionsDeduplicatesTopBoundaryHeights)
{
    Path::Area area = makeBoxArea(10.0);
    const double tol = area.getParams().SectionTolerance;

    auto topDuplicate = area.makeSections(Path::Area::SectionModeAbsolute, false, {10.0, 10.0});
    ASSERT_EQ(topDuplicate.size(), 1U);
    EXPECT_NEAR(sectionZ(*topDuplicate[0]), 10.0 - tol, 1e-5);

    auto topAboveAndWithinTol = area.makeSections(
        Path::Area::SectionModeAbsolute,
        false,
        {15.0, 12.0, 10.0, 10.0 - tol * 0.5}
    );
    ASSERT_EQ(topAboveAndWithinTol.size(), 1U);
    EXPECT_NEAR(sectionZ(*topAboveAndWithinTol[0]), 10.0 - tol, 1e-5);

    auto bottomDuplicate = area.makeSections(Path::Area::SectionModeAbsolute, false, {0.0, 0.0, -5.0});
    ASSERT_EQ(bottomDuplicate.size(), 1U);
    EXPECT_NEAR(sectionZ(*bottomDuplicate[0]), tol, 1e-5);

    auto interior = area.makeSections(Path::Area::SectionModeAbsolute, false, {8.0, 5.0, 2.0});
    ASSERT_EQ(interior.size(), 3U);
    EXPECT_NEAR(sectionZ(*interior[0]), 8.0, 1e-5);
    EXPECT_NEAR(sectionZ(*interior[1]), 5.0, 1e-5);
    EXPECT_NEAR(sectionZ(*interior[2]), 2.0, 1e-5);

    auto mixed = area.makeSections(
        Path::Area::SectionModeAbsolute,
        false,
        {12.0, 10.0, 7.0, 3.0, 0.0, -2.0}
    );
    ASSERT_EQ(mixed.size(), 4U);
    EXPECT_NEAR(sectionZ(*mixed[0]), 10.0 - tol, 1e-5);
    EXPECT_NEAR(sectionZ(*mixed[1]), 7.0, 1e-5);
    EXPECT_NEAR(sectionZ(*mixed[2]), 3.0, 1e-5);
    EXPECT_NEAR(sectionZ(*mixed[3]), tol, 1e-5);
}

TEST(AreaTest, makeSectionsDeduplicatesTopAcrossModesAndProjection)
{
    Path::Area area = makeBoxArea(10.0);
    const double tol = area.getParams().SectionTolerance;

    auto boundBoxSections = area.makeSections(
        Path::Area::SectionModeBoundBox,
        false,
        {-2.0, 0.0, 5.0, 10.0, 12.0}
    );
    ASSERT_EQ(boundBoxSections.size(), 3U);
    EXPECT_NEAR(sectionZ(*boundBoxSections[0]), 10.0 - tol, 1e-5);
    EXPECT_NEAR(sectionZ(*boundBoxSections[1]), 5.0, 1e-5);
    EXPECT_NEAR(sectionZ(*boundBoxSections[2]), tol, 1e-5);

    const TopoDS_Shape topPlane = BRepBuilderAPI_MakeFace(
        gp_Pln(gp_Pnt(0.0, 0.0, 10.0), gp_Dir(0.0, 0.0, 1.0)),
        -10.0,
        10.0,
        -10.0,
        10.0
    ).Face();
    auto workplaneSections = area.makeSections(
        Path::Area::SectionModeWorkplane,
        false,
        {-2.0, 0.0, 5.0, 10.0, 12.0},
        topPlane
    );
    ASSERT_EQ(workplaneSections.size(), 3U);
    EXPECT_NEAR(sectionZ(*workplaneSections[0]), 10.0 - tol, 1e-5);
    EXPECT_NEAR(sectionZ(*workplaneSections[1]), 5.0, 1e-5);
    EXPECT_NEAR(sectionZ(*workplaneSections[2]), tol, 1e-5);

    auto projectedSections = area.makeSections(
        Path::Area::SectionModeAbsolute,
        true,
        {12.0, 10.0}
    );
    ASSERT_EQ(projectedSections.size(), 1U);
    EXPECT_NEAR(sectionZ(*projectedSections[0]), 10.0 - tol, 1e-5);
}
// NOLINTEND(cppcoreguidelines-*,readability-*)

// SPDX-License-Identifier: LGPL-2.1-or-later

#include <gtest/gtest.h>

#include <Mod/CAM/PathSimulator/AppGL/SimShapes.h>
#include <Mod/CAM/PathSimulator/AppGL/DlgCAMSimulator.h>

TEST(SimShapeTest, MaximumDimensionUsesYExtent)
{
    CAMSimulator::SimShape shape;
    shape.verts.emplace_back(0.0F, 0.0F, 0.0F);
    shape.verts.emplace_back(1.0F, 100.0F, 1.0F);

    EXPECT_FLOAT_EQ(shape.maxDimension(), 100.0F);
}

TEST(SimShapeTest, MaximumDimensionUsesTranslatedZExtent)
{
    CAMSimulator::SimShape shape;
    shape.verts.emplace_back(10.0F, -20.0F, 50.0F);
    shape.verts.emplace_back(11.0F, -18.0F, 250.0F);

    EXPECT_FLOAT_EQ(shape.maxDimension(), 200.0F);
}

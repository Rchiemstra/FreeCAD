// SPDX-License-Identifier: LGPL-2.1-or-later

#include <gtest/gtest.h>

#include <Mod/CAM/PathSimulator/AppGL/MillPathSegment.h>

// This executable compiles the real segment and end mill implementations, but
// replaces Shape's rendering and GPU-buffer operations so no GL context is needed.
// It does not link CAMSimulator, so these stand-ins cannot override its symbols.
namespace CAMSimulator
{
Shape::~Shape() = default;
void Shape::FreeResources() {}
void Shape::Render(const mat4x4&, const mat4x4&) const {}
void Shape::RotateProfile(const float*, int, float, float, int, bool) {}
void Shape::ExtrudeProfileLinear(const float*, int, float, float, float, float, bool, bool) {}
void Shape::ExtrudeProfileRadial(const float*, int, float, float, float, bool, bool) {}
}  // namespace CAMSimulator

TEST(MillPathSegmentTest, ArcStepAngleRespectsResolution)
{
    using namespace CAMSimulator;
    ASSERT_FLOAT_EQ(MillPathSegment::SetQuality(1.0F, 80.0F), 4.0F);
    const EndMill endmill({1.0F, 0.0F, 0.0F, 1.0F}, 1, 2.0F);
    MillMotion from;
    from.x = 5.0F;
    MillMotion to;
    to.cmd = eRotateCCW;
    to.y = 5.0F;
    to.i = -5.0F;

    const MillPathSegment segment(endmill, from, to);
    EXPECT_EQ(segment.numSimSteps, 3);
}

TEST(MillPathSegmentTest, ArcRadiusBelowResolutionUsesMinimumAngle)
{
    using namespace CAMSimulator;
    ASSERT_FLOAT_EQ(MillPathSegment::SetQuality(1.0F, 80.0F), 4.0F);
    const EndMill endmill({1.0F, 0.0F, 0.0F, 1.0F}, 1, 2.0F);
    MillMotion from;
    from.x = 2.0F;
    MillMotion to;
    to.cmd = eRotateCCW;
    to.y = 2.0F;
    to.i = -2.0F;

    const MillPathSegment segment(endmill, from, to);
    EXPECT_EQ(segment.numSimSteps, 47);
}

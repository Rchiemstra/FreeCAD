// SPDX-License-Identifier: LGPL-2.1-or-later

#include <gtest/gtest.h>
#include <memory>

#include <Mod/Robot/App/PropertyTrajectory.h>
#include <Mod/Robot/App/Trajectory.h>
#include <Mod/Robot/App/Waypoint.h>
#include "src/App/InitApplication.h"

class RobotPropertyTest: public ::testing::Test
{
protected:
    static void SetUpTestSuite() { tests::initApplication(); }
};

TEST_F(RobotPropertyTest, TrajectorySetCopyAndPaste)
{
    Robot::Trajectory trajectory;
    trajectory.addWaypoint(Robot::Waypoint("First", Base::Placement()));
    trajectory.addWaypoint(Robot::Waypoint("Second", Base::Placement()));
    Robot::PropertyTrajectory source;
    source.setValue(trajectory);
    ASSERT_EQ(source.getValue().getSize(), 2U);
    EXPECT_EQ(source.getValue().getWaypoint(0).Name, "First");
    std::unique_ptr<App::Property> copy(source.Copy());
    Robot::PropertyTrajectory target;
    target.Paste(*copy);
    ASSERT_EQ(target.getValue().getSize(), 2U);
    EXPECT_EQ(target.getValue().getWaypoint(1).Name, "Second");
    Robot::Trajectory replacement;
    replacement.addWaypoint(Robot::Waypoint("Replacement", Base::Placement()));
    target.setValue(replacement);
    EXPECT_EQ(target.getValue().getSize(), 1U);
    EXPECT_EQ(source.getValue().getSize(), 2U);
}

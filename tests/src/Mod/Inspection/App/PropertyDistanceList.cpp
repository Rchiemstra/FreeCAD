// SPDX-License-Identifier: LGPL-2.1-or-later

#include <gtest/gtest.h>
#include <memory>
#include <vector>

#include <Mod/Inspection/App/InspectionFeature.h>
#include "src/App/InitApplication.h"

class InspectionPropertyTest: public ::testing::Test
{
protected:
    static void SetUpTestSuite() { tests::initApplication(); }
};

TEST_F(InspectionPropertyTest, DistanceListSetCopyAndPaste)
{
    Inspection::PropertyDistanceList source;
    source.setValue(1.25F);
    ASSERT_EQ(source.getSize(), 1);
    EXPECT_FLOAT_EQ(source[0], 1.25F);
    source.setValues({2.5F, -0.75F, 4.0F});
    const std::vector<float> expected {2.5F, -0.75F, 4.0F};
    EXPECT_EQ(source.getValues(), expected);
    std::unique_ptr<App::Property> copy(source.Copy());
    Inspection::PropertyDistanceList target;
    target.Paste(*copy);
    EXPECT_EQ(target.getValues(), expected);
    target.setValue(8.0F);
    EXPECT_EQ(source.getValues(), expected);
    EXPECT_FLOAT_EQ(target[0], 8.0F);
}

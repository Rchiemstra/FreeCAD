// SPDX-License-Identifier: LGPL-2.1-or-later

#include <array>

#include <gtest/gtest.h>
#include <QScopeGuard>

#include <Inventor/SoPath.h>
#include <Inventor/lists/SoPathList.h>
#include <Inventor/actions/SoSearchAction.h>
#include <Inventor/nodes/SoBaseColor.h>
#include <Inventor/nodes/SoCylinder.h>
#include <Inventor/nodes/SoSeparator.h>
#include <Inventor/nodes/SoTransform.h>

#include <Base/Color.h>
#include <Gui/Inventor/SoFCPlacementIndicatorKit.h>
#include <Gui/SoLabelNodes.h>
#include <Gui/Inventor/SoAxisCrossKit.h>
#include <Gui/ViewParams.h>
#include <Gui/Utilities.h>

#include "QtApplicationEnvironment.h"

namespace
{
class SoFCPlacementIndicatorKitTest: public ::testing::Test
{
protected:
    static void SetUpTestSuite()
    {
        Gui::Test::ensureGuiApplication();
    }
};

void checkAxes(Gui::SoFCPlacementIndicatorKit* kit, bool colored)
{
    const std::array<unsigned long, 3> colors = {
        Gui::ViewParams::instance()->getAxisXColor(),
        Gui::ViewParams::instance()->getAxisYColor(),
        Gui::ViewParams::instance()->getAxisZColor()
    };
    auto* root = static_cast<Gui::SoShapeScale*>(kit->getPart("root", false));
    ASSERT_NE(root, nullptr);
    auto* geometry = root->getPart("shape", false);
    ASSERT_NE(geometry, nullptr);
    SoSearchAction search;
    search.setSearchingAll(true);
    search.setInterest(SoSearchAction::ALL);
    search.setType(SoBaseColor::getClassTypeId());
    search.apply(geometry);
    const auto& colorPaths = search.getPaths();
    ASSERT_EQ(colorPaths.getLength(), colored ? 4 : 1);
    auto* neutral = static_cast<SoBaseColor*>(colorPaths[0]->getTail());
    EXPECT_EQ(
        neutral->rgb[0],
        Base::Color::fromPackedRGBA<SbColor>(Gui::ViewParams::instance()->getNeutralColor())
    );

    search.reset();
    search.setSearchingAll(true);
    search.setInterest(SoSearchAction::ALL);
    search.setType(SoCylinder::getClassTypeId());
    search.apply(geometry);
    const auto& paths = search.getPaths();
    ASSERT_EQ(paths.getLength(), 3);
    for (int i = 0; i < paths.getLength(); ++i) {
        auto* cylinder = static_cast<SoCylinder*>(paths[i]->getTail());
        EXPECT_FLOAT_EQ(cylinder->height.getValue(), kit->axisLength.getValue());
        EXPECT_GT(cylinder->radius.getValue(), 0.0F);
        auto* axis = static_cast<SoSeparator*>(paths[i]->getNodeFromTail(1));
        ASSERT_EQ(axis->getNumChildren(), colored ? 3 : 2);
        if (colored) {
            ASSERT_TRUE(axis->getChild(0)->isOfType(SoBaseColor::getClassTypeId()));
            auto* color = static_cast<SoBaseColor*>(axis->getChild(0));
            EXPECT_EQ(
                color->rgb[0],
                Base::convertTo<SbColor>(Base::Color(static_cast<uint32_t>(colors[i])))
            );
        }
        EXPECT_TRUE(axis->getChild(colored ? 1 : 0)->isOfType(SoTransform::getClassTypeId()));
        EXPECT_EQ(axis->getChild(colored ? 2 : 1), cylinder);
    }
}
}  // namespace

TEST_F(SoFCPlacementIndicatorKitTest, coloredAxisRebuildsExistingGeometry)
{
    auto* kit = new Gui::SoFCPlacementIndicatorKit;
    kit->ref();
    const auto unref = qScopeGuard([kit] { kit->unref(); });
    kit->axisLabels.set1Value(0, "X axis");
    auto* root = static_cast<Gui::SoShapeScale*>(kit->getPart("root", false));
    ASSERT_NE(root, nullptr);
    SoSearchAction search;
    search.setSearchingAll(true);
    search.setInterest(SoSearchAction::ALL);
    search.setType(Gui::SoFrameLabel::getClassTypeId());
    search.apply(root->getPart("shape", false));
    ASSERT_EQ(search.getPaths().getLength(), 3);
    auto* label = static_cast<Gui::SoFrameLabel*>(search.getPaths()[0]->getTail());
    EXPECT_STREQ(label->string[0].getString(), "X axis");

    kit->parts = Gui::SoFCPlacementIndicatorKit::Axes;
    kit->axes = Gui::SoFCPlacementIndicatorKit::X;
    search.reset();
    search.setSearchingAll(true);
    search.setInterest(SoSearchAction::ALL);
    search.setType(SoCylinder::getClassTypeId());
    search.apply(root->getPart("shape", false));
    EXPECT_EQ(search.getPaths().getLength(), 1);
    kit->axes = Gui::SoFCPlacementIndicatorKit::AllAxes;
    kit->axisLength = 0.75F;

    ASSERT_TRUE(kit->coloredAxis.getValue());
    checkAxes(kit, true);
    kit->coloredAxis = false;
    checkAxes(kit, false);
    kit->coloredAxis = true;
    checkAxes(kit, true);
}

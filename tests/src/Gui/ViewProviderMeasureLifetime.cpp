// SPDX-License-Identifier: LGPL-2.1-or-later

#include <gtest/gtest.h>
#include <Inventor/actions/SoGetBoundingBoxAction.h>
#include <Inventor/nodes/SoCube.h>
#include <Inventor/nodes/SoSeparator.h>
#include <Gui/SoLabelNodes.h>
#include <Base/Interpreter.h>
#include <Mod/Measure/Gui/ViewProviderMeasureBase.h>
#include "QtApplicationEnvironment.h"

namespace
{
class MeasureProviderForTest: public MeasureGui::ViewProviderMeasureBase
{
public:
    SoSeparator* secondary() const { return pLineSeparatorSecondary; }
    void addGeometry()
    {
        pLineSeparator->addChild(new SoCube);
    }
    SoSeparator* root() const
    {
        return pRootSeparator;
    }
    void moveLabel()
    {
        const unsigned char pixel[] = {255, 255, 255, 255};
        pLabel->image.setValue(SbVec2s(1, 1), 4, pixel);
        LabelPosition.setValue(Base::Vector3d(1000000, 0, 0));
        setLabelTranslation(toSbVec3f(LabelPosition.getValue()));
    }
};

TEST(ViewProviderMeasureLifetime, excludesMovedLabelFromBoundingBox)
{
    Gui::Test::ensureGuiApplication();
    Base::Interpreter().runString("import MeasureGui");
    MeasureProviderForTest provider;
    provider.addGeometry();
    provider.moveLabel();

    SoGetBoundingBoxAction action(SbViewportRegion(800, 600));
    action.apply(provider.root());
    const SbBox3f box = action.getBoundingBox();
    ASSERT_FALSE(box.isEmpty());
    EXPECT_NEAR(box.getMin()[0], -1.0, 0.01);
    EXPECT_NEAR(box.getMax()[0], 1.0, 0.01);
    EXPECT_NEAR(box.getMin()[1], -1.0, 0.01);
    EXPECT_NEAR(box.getMax()[1], 1.0, 0.01);
    EXPECT_NEAR(box.getMin()[2], -1.0, 0.01);
    EXPECT_NEAR(box.getMax()[2], 1.0, 0.01);
}

TEST(ViewProviderMeasureLifetime, releasesSecondarySeparatorOnDestruction)
{
    Gui::Test::ensureGuiApplication();
    Base::Interpreter().runString("import MeasureGui");
    auto* provider = new MeasureProviderForTest;
    auto* secondary = provider->secondary();
    secondary->ref();
    delete provider;
    EXPECT_EQ(secondary->getRefCount(), 1);
    secondary->unref();
}
}

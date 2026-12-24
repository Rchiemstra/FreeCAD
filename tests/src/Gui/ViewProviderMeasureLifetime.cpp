// SPDX-License-Identifier: LGPL-2.1-or-later

#include <gtest/gtest.h>
#include <Inventor/nodes/SoSeparator.h>
#include <Base/Interpreter.h>
#include <Mod/Measure/Gui/ViewProviderMeasureBase.h>
#include "QtApplicationEnvironment.h"

namespace
{
class MeasureProviderForTest: public MeasureGui::ViewProviderMeasureBase
{
public:
    SoSeparator* secondary() const { return pLineSeparatorSecondary; }
};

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

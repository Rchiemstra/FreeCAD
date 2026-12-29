// SPDX-License-Identifier: LGPL-2.1-or-later

#include <gtest/gtest.h>

#include <Inventor/errors/SoDebugError.h>

#include <Gui/Inventor/Draggers/SoLinearDragger.h>
#include <Gui/Inventor/Draggers/SoPlanarDragger.h>
#include <Gui/Inventor/Draggers/SoRotationDragger.h>
#include <Gui/Inventor/Draggers/SoTransformDragger.h>

#include <string>
#include <vector>

#include "QtApplicationEnvironment.h"

namespace Gui
{
class DraggerRoundingTestAccessor
{
public:
    static SbVec3f linear(SoLinearDragger& d, const SbVec3f& v, float i)
    {
        return d.roundTranslation(v, i);
    }
    static SbVec3f planar(SoPlanarDragger& d, const SbVec3f& v, float i)
    {
        return d.roundTranslation(v, i);
    }
    static int rotation(SoRotationDragger& d, float v)
    {
        return d.roundIncrement(v);
    }
};
}  // namespace Gui

namespace
{
class CoinErrors
{
public:
    CoinErrors()
        : previous(SoDebugError::getHandlerCallback())
        , previousData(SoDebugError::getHandlerData())
    {
        SoDebugError::setHandlerCallback(record, this);
    }

    ~CoinErrors()
    {
        SoDebugError::setHandlerCallback(previous, previousData);
    }

    bool contains(const std::string& text) const
    {
        for (const auto& message : messages) {
            if (message.find(text) != std::string::npos) {
                return true;
            }
        }
        return false;
    }

private:
    static void record(const SoError* error, void* data)
    {
        auto* self = static_cast<CoinErrors*>(data);
        self->messages.emplace_back(error->getDebugString().getString());
        if (self->previous) {
            self->previous(error, self->previousData);
        }
    }

    SoErrorCB* previous;
    void* previousData;
    std::vector<std::string> messages;
};

class SoTransformDraggerTest: public ::testing::Test
{
protected:
    static void SetUpTestSuite()
    {
        Gui::Test::ensureGuiApplication();
    }
};

TEST_F(SoTransformDraggerTest, ContainersStartWithValidIdentityRotations)
{
    CoinErrors errors;
    auto* linear = new Gui::SoLinearDraggerContainer;
    auto* angular = new Gui::SoRotationDraggerContainer;
    linear->ref();
    angular->ref();

    EXPECT_TRUE(linear->rotation.getValue().equals(SbRotation::identity(), 1e-6f));
    EXPECT_TRUE(angular->rotation.getValue().equals(SbRotation::identity(), 1e-6f));
    angular->unref();
    linear->unref();
    EXPECT_FALSE(errors.contains("Quarternion has zero length"));
}

TEST_F(SoTransformDraggerTest, DestructionHandlesScheduledAndIdleSensors)
{
    CoinErrors errors;
    for (bool schedule : {false, true}) {
        auto* dragger = new Gui::SoTransformDragger;
        dragger->ref();
        if (schedule) {
            dragger->idleSensor.schedule();
        }
        dragger->unref();
    }
    EXPECT_FALSE(errors.contains("tried to unschedule a sensor which is not scheduled"));
}

TEST_F(SoTransformDraggerTest, RoundsDraggerIncrementsSymmetrically)
{
    constexpr float increment = 2.0f;
    struct Case
    {
        float steps;
        int count;
    };
    const Case cases[] = {
        {0.0f, 0},
        {0.25f, 0},
        {-0.25f, 0},
        {0.5f, 1},
        {-0.5f, -1},
        {0.75f, 1},
        {-0.75f, -1},
        {1.5f, 2},
        {-1.5f, -2},
        {1.75f, 2},
        {-1.75f, -2}
    };
    auto* linear = new Gui::SoLinearDragger;
    auto* planar = new Gui::SoPlanarDragger;
    auto* rotation = new Gui::SoRotationDragger;
    linear->ref();
    planar->ref();
    rotation->ref();
    rotation->rotationIncrement = increment;
    for (const auto& test : cases) {
        SCOPED_TRACE(test.steps);
        const float value = test.steps * increment;
        const float expected = test.count * increment;
        auto linearResult
            = Gui::DraggerRoundingTestAccessor::linear(*linear, SbVec3f(3, value, 4), increment);
        EXPECT_FLOAT_EQ(linearResult[0], 0);
        EXPECT_FLOAT_EQ(linearResult[1], expected);
        EXPECT_FLOAT_EQ(linearResult[2], 0);
        EXPECT_EQ(linear->translationIncrementCount.getValue(), test.count);
        auto planarResult
            = Gui::DraggerRoundingTestAccessor::planar(*planar, SbVec3f(value, -value, 4), increment);
        EXPECT_FLOAT_EQ(planarResult[0], expected);
        EXPECT_FLOAT_EQ(planarResult[1], -expected);
        EXPECT_FLOAT_EQ(planarResult[2], 0);
        EXPECT_EQ(planar->translationIncrementXCount.getValue(), test.count);
        EXPECT_EQ(planar->translationIncrementYCount.getValue(), -test.count);
        EXPECT_EQ(Gui::DraggerRoundingTestAccessor::rotation(*rotation, value), test.count);
    }
    auto linearZero = Gui::DraggerRoundingTestAccessor::linear(*linear, SbVec3f(0, 1, 0), 0);
    EXPECT_FLOAT_EQ(linearZero[1], 0);
    EXPECT_EQ(linear->translationIncrementCount.getValue(), 0);
    auto planarZero = Gui::DraggerRoundingTestAccessor::planar(*planar, SbVec3f(1, -1, 0), 0);
    EXPECT_FLOAT_EQ(planarZero[0], 0);
    EXPECT_FLOAT_EQ(planarZero[1], 0);
    EXPECT_EQ(planar->translationIncrementXCount.getValue(), 0);
    EXPECT_EQ(planar->translationIncrementYCount.getValue(), 0);
    rotation->rotationIncrement = 0;
    EXPECT_EQ(Gui::DraggerRoundingTestAccessor::rotation(*rotation, 1), 0);
    rotation->unref();
    planar->unref();
    linear->unref();
}
}  // namespace

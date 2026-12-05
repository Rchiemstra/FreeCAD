// SPDX-License-Identifier: LGPL-2.1-or-later

#include <gtest/gtest.h>

#include <algorithm>
#include <string>
#include <vector>

#include <App/MeasureManager.h>

#include <src/App/InitApplication.h>

// The manager has no way to unregister a type, so these tests use identifiers of
// their own and validators that reject every real selection.
class MeasureManagerTest: public ::testing::Test
{
protected:
    static void SetUpTestSuite()
    {
        tests::initApplication();
    }

    static App::MeasureType* find(const std::string& identifier)
    {
        const auto types = App::MeasureManager::getMeasureTypes();
        const auto found = std::ranges::find(types, identifier, &App::MeasureType::identifier);
        return found == types.end() ? nullptr : *found;
    }

    static bool acceptEmpty(const App::MeasureSelection& selection)
    {
        return selection.empty();
    }

    static bool reject(const App::MeasureSelection&)
    {
        return false;
    }
};

TEST_F(MeasureManagerTest, registeredTypeKeepsItsValues)
{
    const std::string identifier = "MeasureManagerTestStrings";
    ASSERT_EQ(find(identifier), nullptr);
    const auto before = App::MeasureManager::getMeasureTypes().size();

    App::MeasureManager::addMeasureType(identifier,
                                        std::string("Label"),
                                        std::string("Test::Measure"),
                                        acceptEmpty,
                                        reject);

    EXPECT_EQ(App::MeasureManager::getMeasureTypes().size(), before + 1);
    const auto* type = find(identifier);
    ASSERT_NE(type, nullptr);
    EXPECT_EQ(type->label, "Label");
    EXPECT_EQ(type->measureObject, "Test::Measure");
    EXPECT_FALSE(type->isPython);
    EXPECT_EQ(type->pythonClass, nullptr);
}

TEST_F(MeasureManagerTest, validTypesFollowValidatorAndPriority)
{
    App::MeasureManager::addMeasureType("MeasureManagerTestPlain",
                                        "Plain",
                                        "Test::Measure",
                                        acceptEmpty,
                                        nullptr);
    App::MeasureManager::addMeasureType("MeasureManagerTestPriority",
                                        "Priority",
                                        "Test::Measure",
                                        acceptEmpty,
                                        acceptEmpty);
    App::MeasureManager::addMeasureType("MeasureManagerTestInvalid",
                                        "Invalid",
                                        "Test::Measure",
                                        reject,
                                        acceptEmpty);
    auto* plain = find("MeasureManagerTestPlain");
    auto* priority = find("MeasureManagerTestPriority");
    auto* invalid = find("MeasureManagerTestInvalid");
    ASSERT_NE(plain, nullptr);
    ASSERT_NE(priority, nullptr);
    ASSERT_NE(invalid, nullptr);

    const auto valid = App::MeasureManager::getValidMeasureTypes({}, "");
    const auto plainPosition = std::ranges::find(valid, plain);
    const auto priorityPosition = std::ranges::find(valid, priority);
    ASSERT_NE(plainPosition, valid.end());
    ASSERT_NE(priorityPosition, valid.end());
    EXPECT_LT(priorityPosition, plainPosition);
    EXPECT_EQ(std::ranges::find(valid, invalid), valid.end());

    EXPECT_EQ(App::MeasureManager::getValidMeasureTypes({}, "MeasureManagerTestPlain"),
              std::vector<App::MeasureType*> {plain});
}

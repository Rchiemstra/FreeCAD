// SPDX-License-Identifier: LGPL-2.1-or-later

#include <gtest/gtest.h>
#include <App/private/MainThreadSignalTestHooks.h>

#include <string_view>

namespace
{
// Inspect the actual fixture boundary, including TearDown, rather than only
// testing the save/restore helper in isolation. Suite setup has already run.
class MainThreadSignalHookIsolation: public testing::EmptyTestEventListener
{
    void OnTestStart(const testing::TestInfo& info) override
    {
        const std::string_view suite = info.test_suite_name();
        checking = suite == "GuiPythonGateTest" || suite == "SelectionPythonThreadTest"
            || suite == "PythonSelection/RemainingSelectionMutatorTest"
            || suite == "GuiDocumentObserverPythonTest" || suite == "UpdateGuiThreadTest"
            || suite == "SelectionRecomputeDeletionTest"
            || suite == "DeferredDocumentObserverDeliveryTest";
        if (checking) {
            previous = App::Test::currentMainThreadSignalHooks();
        }
    }

    void OnTestEnd(const testing::TestInfo&) override
    {
        if (!checking) {
            return;
        }
        const auto current = App::Test::currentMainThreadSignalHooks();
        EXPECT_EQ(current.isMainThread, previous.isMainThread)
            << "Fixture did not restore the main-thread predicate";
        EXPECT_EQ(current.invoke, previous.invoke)
            << "Fixture did not restore the main-thread dispatcher";
        EXPECT_EQ(current.service, previous.service)
            << "Fixture did not restore the main-thread service hook";
        // A failed isolation check must not expose later tests to unsafe GUI
        // dispatch. The assertions above still fail the offending test.
        (void)App::Test::exchangeMainThreadSignalHooks(previous);
    }

    App::Test::MainThreadSignalHooks previous {};
    bool checking {false};
};

const auto installed = [] {
    testing::UnitTest::GetInstance()->listeners().Append(new MainThreadSignalHookIsolation);
    return true;
}();
}  // namespace

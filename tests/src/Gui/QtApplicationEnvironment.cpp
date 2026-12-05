// SPDX-License-Identifier: LGPL-2.1-or-later

#include <gtest/gtest.h>

#include <QApplication>

#include <App/MainThreadSignal.h>
#include <Gui/Application.h>

namespace
{

// Whichever test runs first creates the QApplication, and all later ones share
// it. Delete it after the last test, as FreeCAD does when it exits: Qt frees its
// font, paint engine and OpenGL context caches only then.
class QtApplicationEnvironment: public ::testing::Environment
{
public:
    void TearDown() override
    {
        delete QCoreApplication::instance();
    }
};

::testing::Environment* const qtApplicationEnvironment
    = ::testing::AddGlobalTestEnvironment(new QtApplicationEnvironment);

// Without the hooks of Gui::Application, signals run on the document's worker
// thread and change live widgets there. The damage shows up much later, as a
// crash in an unrelated test, so blame the test that leaves them cleared.
class MainThreadHooksListener: public ::testing::EmptyTestEventListener
{
public:
    void OnTestEnd(const ::testing::TestInfo& /*test*/) override
    {
        const bool missing = Gui::Application::Instance && !App::MainThreadSignalConfig::hasHooks();
        if (missing && !hooksMissing) {
            ADD_FAILURE() << "The test cleared the main-thread hooks of Gui::Application. "
                             "Use tests::ScopedMainThreadHooks to restore them.";
        }
        hooksMissing = missing;
    }

private:
    // Only the first test is to blame, the ones after it start without hooks.
    bool hooksMissing = false;
};

[[maybe_unused]] const bool mainThreadHooksListener = [] {
    ::testing::UnitTest::GetInstance()->listeners().Append(new MainThreadHooksListener);
    return true;
}();

}  // namespace

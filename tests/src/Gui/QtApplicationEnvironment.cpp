// SPDX-License-Identifier: LGPL-2.1-or-later

#include <gtest/gtest.h>

#include <QApplication>

#include <App/MainThreadSignal.h>
#include <App/private/MainThreadSignalTestHooks.h>
#include <Gui/Application.h>
#include <Gui/private/GuiMainThreadSignalTestHooks.h>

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

// Test fixtures replace the hooks of Gui::Application for their own work. If
// one leaves a replacement (or a cleared pair) behind, later recomputes deliver
// signals on the document's worker thread, change live widgets there and
// corrupt Qt's timer list. The crash then appears much later, in an unrelated
// test, so blame the test that changed the hooks, or the first test that runs
// with the pair already missing, and restore them before the next one starts.
class MainThreadHooksListener: public ::testing::EmptyTestEventListener
{
public:
    void OnTestStart(const ::testing::TestInfo& /*test*/) override
    {
        previous = App::Test::currentMainThreadSignalHooks();
        applicationPresent = Gui::Application::Instance != nullptr;
    }

    void OnTestEnd(const ::testing::TestInfo& /*test*/) override
    {
        const auto current = App::Test::currentMainThreadSignalHooks();
        const bool applicationNow = Gui::Application::Instance != nullptr;
        const bool hooksPresent = App::MainThreadSignalConfig::hasHooks();
        const auto guiHooks = Gui::Test::mainThreadSignalHooks();
        const bool guiOwned = current.isMainThread == guiHooks.isMainThread
            && current.invoke == guiHooks.invoke && current.service == guiHooks.service;

        // A test may legitimately create Gui::Application itself, for example
        // CollaborationDomainIntegrationStandalone. Accept only the pair the
        // application installed; adopt it instead of restoring the stale
        // no-application pair. Anything else is an initialization-time leak:
        // restore the genuine application owner, not the stale pair.
        if (!applicationPresent && applicationNow) {
            if (guiOwned) {
                hooksMissing = false;
                return;
            }
            ADD_FAILURE() << "The test replaced the main-thread hooks of the new Gui::Application. "
                             "Use tests::ScopedMainThreadHooks to restore them.";
            hooksMissing = false;
            (void)App::Test::exchangeMainThreadSignalHooks(guiHooks);
            return;
        }

        // Keep the original missing-hooks check: an identical saved/current
        // pair is still unsafe when Gui::Application expects hooks and both
        // sides are null.
        const bool missing = applicationNow && !hooksPresent;
        const bool changed = current.isMainThread != previous.isMainThread
            || current.invoke != previous.invoke || current.service != previous.service;
        if (!missing && !changed) {
            hooksMissing = false;
            return;
        }
        if (missing && !hooksMissing) {
            ADD_FAILURE() << "The test cleared the main-thread hooks of Gui::Application. "
                             "Use tests::ScopedMainThreadHooks to restore them.";
        }
        if (changed) {
            ADD_FAILURE() << "The test did not restore the main-thread hooks of Gui::Application. "
                             "Use tests::ScopedMainThreadHooks to restore them.";
        }
        hooksMissing = missing;
        // A failing check must not expose later tests to unsafe GUI dispatch.
        (void)App::Test::exchangeMainThreadSignalHooks(previous);
    }

private:
    App::Test::MainThreadSignalHooks previous {};
    bool applicationPresent = false;
    // Only the first test is to blame for an already-missing pair; the ones
    // after it start in the same state.
    bool hooksMissing = false;
};

[[maybe_unused]] const bool mainThreadHooksListener = [] {
    ::testing::UnitTest::GetInstance()->listeners().Append(new MainThreadHooksListener);
    return true;
}();

}  // namespace

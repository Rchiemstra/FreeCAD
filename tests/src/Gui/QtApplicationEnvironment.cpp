// SPDX-License-Identifier: LGPL-2.1-or-later

#include <gtest/gtest.h>

#include <QApplication>
#include <QDir>
#include <QProcess>
#include <QProcessEnvironment>
#include <QTemporaryDir>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <future>
#include <memory>
#include <thread>

#include <App/Application.h>
#include <App/MainThreadSignal.h>
#include <App/private/MainThreadSignalTestHooks.h>
#include <Gui/Application.h>
#include <Gui/MainWindow.h>
#include <Gui/private/GuiMainThreadSignalTestHooks.h>
#include <src/App/InitApplication.h>
#include <src/TimeScale.h>

#include "QtApplicationEnvironment.h"

namespace Gui::Test
{
void ensureGuiApplication(bool createMainWindow)
{
    if (!QApplication::instance()) {
        static int argc = 1;
        static char executable[] = "Gui_tests_run";
        static char* argv[] = {executable, nullptr};
        new QApplication(argc, argv);
    }
    tests::initApplication();
    if (!Gui::Application::Instance) {
        Gui::Application::initApplication();
        Gui::Application::initOpenInventor();
        new Gui::Application(true);
    }
    if (createMainWindow && !Gui::MainWindow::getInstance()) {
        new Gui::MainWindow();
    }
}

void expectIsolatedGuiTest(const QString& testName, const QString& childMarker)
{
    QTemporaryDir childHome;
    ASSERT_TRUE(childHome.isValid());
    QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
    env.insert(childMarker, QStringLiteral("1"));
    env.insert(QStringLiteral("FREECAD_USER_HOME"), childHome.path());
    env.insert(QStringLiteral("HOME"), childHome.path());
    env.insert(QStringLiteral("TMPDIR"), childHome.path());
    env.insert(QStringLiteral("XDG_CONFIG_HOME"), childHome.filePath(QStringLiteral("config")));
    env.insert(QStringLiteral("XDG_DATA_HOME"), childHome.filePath(QStringLiteral("data")));
    env.remove(QStringLiteral("GTEST_TOTAL_SHARDS"));
    env.remove(QStringLiteral("GTEST_SHARD_INDEX"));
    env.remove(QStringLiteral("GTEST_SHARD_STATUS_FILE"));
    env.remove(QStringLiteral("GTEST_OUTPUT"));

    QProcess child;
    child.setProcessEnvironment(env);
    child.setWorkingDirectory(QDir::currentPath());
    child.start(
        QCoreApplication::applicationFilePath(),
        {QStringLiteral("--gtest_filter=") + testName, QStringLiteral("--gtest_repeat=1")}
    );
    ASSERT_TRUE(child.waitForStarted(10000)) << child.errorString().toStdString();
    if (!child.waitForFinished(
        static_cast<int>(tests::scaledTimeout(std::chrono::seconds(60)).count()))) {
        child.kill();
        child.waitForFinished(5000);
        FAIL() << "The isolated test did not finish: " << testName.toStdString();
    }
    const auto output = child.readAllStandardOutput() + child.readAllStandardError();
    EXPECT_EQ(child.exitStatus(), QProcess::NormalExit) << output.toStdString();
    EXPECT_EQ(child.exitCode(), 0) << output.toStdString();
    EXPECT_TRUE(output.contains("[  PASSED  ] 1 test.")) << output.toStdString();
}
}  // namespace Gui::Test

namespace
{

using namespace std::chrono_literals;
using Gui::Test::ensureGuiApplication;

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

bool sameHooks(
    const App::Test::MainThreadSignalHooks& lhs,
    const App::Test::MainThreadSignalHooks& rhs
)
{
    return lhs.isMainThread == rhs.isMainThread && lhs.invoke == rhs.invoke
        && lhs.service == rhs.service;
}

bool hooksInstalled(const App::Test::MainThreadSignalHooks& hooks)
{
    return hooks.isMainThread != nullptr && hooks.invoke != nullptr;
}

// What one test's ownership transition means, separated from reporting so the
// environment tests below can exercise every transition without failing.
struct MainThreadHooksCheck
{
    bool acceptedNewApplication {false};
    bool replacedNewApplication {false};
    bool cleared {false};
    bool notRestored {false};
    bool repair {false};
    App::Test::MainThreadSignalHooks repairHooks {};

    [[nodiscard]] bool failed() const
    {
        return replacedNewApplication || cleared || notRestored;
    }
};

// Test fixtures replace the hooks of Gui::Application for their own work. If
// one leaves a replacement (or a cleared pair) behind, later recomputes deliver
// signals on the document's worker thread, change live widgets there and
// corrupt Qt's timer list. The crash then appears much later, in an unrelated
// test, so blame the test that changed the hooks and restore the genuine
// application owner before the next one starts.
class MainThreadHooksListener: public ::testing::EmptyTestEventListener
{
public:
    void OnTestStart(const ::testing::TestInfo& /*test*/) override
    {
        begin();
    }

    void OnTestEnd(const ::testing::TestInfo& /*test*/) override
    {
        finish();
    }

    // The environment tests drive the same two transitions.
    void begin()
    {
        previous = App::Test::currentMainThreadSignalHooks();
        applicationPresent = Gui::Application::Instance != nullptr;
    }

    [[nodiscard]] MainThreadHooksCheck checkAtEnd() const
    {
        MainThreadHooksCheck check;
        const auto current = App::Test::currentMainThreadSignalHooks();
        const bool applicationNow = Gui::Application::Instance != nullptr;
        const auto guiHooks = Gui::Test::mainThreadSignalHooks();

        // A test may legitimately create Gui::Application itself, for example
        // CollaborationDomainIntegrationStandalone. Accept only the pair the
        // application installed; adopt it instead of restoring the stale
        // no-application pair. Anything else is an initialization-time leak:
        // restore the genuine application owner, not the stale pair.
        if (!applicationPresent && applicationNow) {
            if (sameHooks(current, guiHooks)) {
                check.acceptedNewApplication = true;
                return check;
            }
            check.replacedNewApplication = true;
            check.repair = true;
            check.repairHooks = guiHooks;
            return check;
        }

        const bool missing = applicationNow && !hooksInstalled(current);
        const bool changed = !sameHooks(current, previous);
        if (!missing && !changed) {
            return check;
        }

        if (missing && hooksInstalled(previous)) {
            check.cleared = true;
        }
        if (changed) {
            check.notRestored = true;
        }
        check.repair = true;
        if (hooksInstalled(previous)) {
            check.repairHooks = previous;
        }
        else if (applicationNow) {
            // The hooks were already missing when this test started, so this
            // test did not clear them and cannot be blamed for it. Restore the
            // genuine GUI owner, never the empty pre-test pair: later tests
            // must still receive signals on the main thread.
            check.repairHooks = guiHooks;
        }
        else {
            check.repairHooks = previous;
        }
        return check;
    }

    MainThreadHooksCheck finish()
    {
        const auto check = checkAtEnd();
        if (check.replacedNewApplication) {
            ADD_FAILURE() << "The test replaced the main-thread hooks of the new Gui::Application. "
                             "Use tests::ScopedMainThreadHooks to restore them.";
        }
        if (check.cleared) {
            ADD_FAILURE() << "The test cleared the main-thread hooks of Gui::Application. "
                             "Use tests::ScopedMainThreadHooks to restore them.";
        }
        if (check.notRestored) {
            ADD_FAILURE() << "The test did not restore the main-thread hooks of Gui::Application. "
                             "Use tests::ScopedMainThreadHooks to restore them.";
        }
        // A failing check must not expose later tests to unsafe GUI dispatch.
        if (check.repair) {
            static_cast<void>(App::Test::exchangeMainThreadSignalHooks(check.repairHooks));
        }
        return check;
    }

private:
    App::Test::MainThreadSignalHooks previous {};
    bool applicationPresent = false;
};

[[maybe_unused]] const bool mainThreadHooksListener = [] {
    ::testing::UnitTest::GetInstance()->listeners().Append(new MainThreadHooksListener);
    return true;
}();

// The listener must accept exactly the hooks that a fresh
// Gui::Application installs, not treat the expected lazy initialization as a
// leak. Run that transition in a child process so the check does not depend on
// test order, source order or filters: the child starts without Gui::Application.
TEST(MainThreadHooksEnvironmentTest, acceptsHooksInstalledByApplicationTheTestCreates)
{
    if (qEnvironmentVariableIsSet("FREECAD_HOOK_ACCEPTANCE_CHILD")) {
        ASSERT_EQ(Gui::Application::Instance, nullptr);
        MainThreadHooksListener listener;
        listener.begin();
        ensureGuiApplication();
        ASSERT_NE(Gui::Application::Instance, nullptr);
        ASSERT_NE(Gui::MainWindow::getInstance(), nullptr);

        const auto check = listener.checkAtEnd();
        EXPECT_FALSE(check.failed());
        EXPECT_TRUE(check.acceptedNewApplication);
        EXPECT_TRUE(App::MainThreadSignalConfig::hasHooks());
        EXPECT_TRUE(sameHooks(
            App::Test::currentMainThreadSignalHooks(),
            Gui::Test::mainThreadSignalHooks()
        ));
        return;
    }

    ensureGuiApplication();
    Gui::Test::expectIsolatedGuiTest(
        QStringLiteral(
            "MainThreadHooksEnvironmentTest.acceptsHooksInstalledByApplicationTheTestCreates"
        ),
        QStringLiteral("FREECAD_HOOK_ACCEPTANCE_CHILD")
    );
}

// The following test must still dispatch through the real GUI hooks. A test
// that only checked a stored pointer would miss a cleared or worker-thread
// dispatcher; this invokes the installed hook from a worker and requires the
// callback on the main thread.
TEST(MainThreadHooksEnvironmentTest, followingTestRetainsWorkingGuiHooks)
{
    ensureGuiApplication();
    ASSERT_NE(Gui::Application::Instance, nullptr);
    const auto guiHooks = Gui::Test::mainThreadSignalHooks();
    ASSERT_TRUE(App::MainThreadSignalConfig::hasHooks());
    ASSERT_TRUE(sameHooks(App::Test::currentMainThreadSignalHooks(), guiHooks));
    ASSERT_TRUE(App::MainThreadSignalConfig::isMainThread());

    struct DispatchResult
    {
        std::atomic<bool> ran {false};
        std::thread::id executedOn {};
    };
    // Keep the queued callback's state alive even if a late GUI pump runs it;
    // the timeout paths below abort instead of letting the test return.
    auto result = std::make_shared<DispatchResult>();

    std::promise<void> workerReturned;
    auto workerReturnedFuture = workerReturned.get_future();
    std::thread worker([&] {
        try {
            App::MainThreadSignalConfig::invoke(
                [result] {
                    result->executedOn = std::this_thread::get_id();
                    result->ran.store(true, std::memory_order_release);
                },
                false
            );
            workerReturned.set_value();
        }
        catch (...) {
            workerReturned.set_exception(std::current_exception());
        }
    });

    // The worker only queues the callback and must return promptly. Bound the
    // join; abort before the test state can expire if it does not.
    if (workerReturnedFuture.wait_for(5s) != std::future_status::ready) {
        std::fputs(
            "hook test worker did not return within 5s; aborting before test state expires\n",
            stderr
        );
        std::abort();
    }
    try {
        workerReturnedFuture.get();
    }
    catch (...) {
        worker.join();
        ADD_FAILURE() << "the installed GUI hook threw while queueing the callback";
        std::abort();
    }
    worker.join();

    // The worker has returned and the callback is queued. One drain runs all
    // queued tasks on this thread; the result assertions below are unchanged.
    static_cast<void>(App::MainThreadSignalConfig::serviceMarshalledTasks(0ms));
    EXPECT_TRUE(result->ran.load(std::memory_order_acquire));
    EXPECT_EQ(result->executedOn, std::this_thread::get_id());
}

// A test can start with the hooks already missing, for example when an earlier
// fixture leaked them outside this listener's view. Repairing that state with
// the saved empty pair leaves every later test unsafe. The listener must put
// the genuine GUI owner back instead.
TEST(MainThreadHooksEnvironmentTest, missingHooksAtStartAreReplacedWithRealGuiHooks)
{
    ensureGuiApplication();
    ASSERT_NE(Gui::Application::Instance, nullptr);
    const auto guiHooks = Gui::Test::mainThreadSignalHooks();

    static_cast<void>(App::Test::exchangeMainThreadSignalHooks({}));
    MainThreadHooksListener listener;
    listener.begin();
    ASSERT_FALSE(App::MainThreadSignalConfig::hasHooks());

    const auto check = listener.checkAtEnd();
    EXPECT_FALSE(check.failed());
    EXPECT_TRUE(check.repair);
    EXPECT_TRUE(sameHooks(check.repairHooks, guiHooks));
    static_cast<void>(App::Test::exchangeMainThreadSignalHooks(check.repairHooks));

    EXPECT_TRUE(App::MainThreadSignalConfig::hasHooks());
    EXPECT_TRUE(sameHooks(App::Test::currentMainThreadSignalHooks(), guiHooks));
}

// A test that replaces the hooks and does not restore them is still blamed and
// the application's own pair comes back before the next test.
TEST(MainThreadHooksEnvironmentTest, replacementWithoutRestoreIsRepairedWithApplicationHooks)
{
    ensureGuiApplication();
    ASSERT_NE(Gui::Application::Instance, nullptr);
    const auto guiHooks = Gui::Test::mainThreadSignalHooks();

    MainThreadHooksListener listener;
    listener.begin();
    auto replacement = guiHooks;
    replacement.service = nullptr;
    static_cast<void>(App::Test::exchangeMainThreadSignalHooks(replacement));

    const auto check = listener.checkAtEnd();
    EXPECT_TRUE(check.notRestored);
    EXPECT_TRUE(check.repair);
    EXPECT_TRUE(sameHooks(check.repairHooks, guiHooks));
    static_cast<void>(App::Test::exchangeMainThreadSignalHooks(check.repairHooks));
    EXPECT_TRUE(sameHooks(App::Test::currentMainThreadSignalHooks(), guiHooks));
}

}  // namespace

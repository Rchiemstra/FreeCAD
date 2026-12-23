// SPDX-License-Identifier: LGPL-2.1-or-later

#include <Python.h>
#include <gtest/gtest.h>
#include <QByteArray>

#include <App/Application.h>
#include <App/CleanupProcess.h>
#include <Base/Interpreter.h>
#include <Gui/Application.h>
#include <Gui/ApplicationPy.h>
#include <Gui/MainWindow.h>
#include <src/App/InitApplication.h>
#include <src/TimeScale.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <thread>
#include <vector>

using namespace std::chrono_literals;

namespace
{

/**
 * Death tests run the production code in a child process. An orderly exit lets
 * the instrumented shared library run its gcov atexit handler, so the coverage
 * gate retains the counters from the child. The test hook is reset to a no-op
 * first, which keeps the production static destructor safe.
 */
[[noreturn]] void finish(int code)
{
    std::exit(code);
}

using Phase = Gui::detail::ThreadedGuiStartupPhase;

std::mutex g_stateMutex;
std::condition_variable g_stateCv;
Phase g_parkAt = Phase::ThreadEntered;
bool g_park = false;
bool g_released = false;
bool g_threadEntered = false;
bool g_beforeSetupMainWindow = false;
bool g_setupInProgress = false;
bool g_eventLoopEntered = false;
bool g_shutdownStarted = false;
bool g_threadFinished = false;
bool g_joinCompleted = false;
bool g_pythonIntactAtShutdown = false;
bool g_pythonIntactAtThreadFinish = false;
bool g_shutdownFromBeforeSetupHook = false;
bool g_shutdownFromThreadEnteredHook = false;
bool g_parkBeforeThreadFinish = false;
bool g_beforeThreadFinish = false;
bool g_releaseFinish = false;
int g_shutdownWaitingCount = 0;
std::thread::id g_guiThreadId;
bool g_parkAtShutdownStarted = false;
bool g_releaseShutdownStarted = false;
bool g_parkedAtShutdownStarted = false;

void resetState(Phase parkAt)
{
    std::lock_guard lock(g_stateMutex);
    g_parkAt = parkAt;
    g_park = true;
    g_released = false;
    g_threadEntered = false;
    g_beforeSetupMainWindow = false;
    g_setupInProgress = false;
    g_eventLoopEntered = false;
    g_shutdownStarted = false;
    g_threadFinished = false;
    g_joinCompleted = false;
    g_pythonIntactAtShutdown = false;
    g_pythonIntactAtThreadFinish = false;
    g_shutdownFromBeforeSetupHook = false;
    g_shutdownFromThreadEnteredHook = false;
    g_parkBeforeThreadFinish = false;
    g_beforeThreadFinish = false;
    g_releaseFinish = false;
    g_shutdownWaitingCount = 0;
    g_guiThreadId = std::thread::id();
    g_parkAtShutdownStarted = false;
    g_releaseShutdownStarted = false;
    g_parkedAtShutdownStarted = false;
}

void onThreadedGuiPhase(Phase phase)
{
    std::unique_lock lock(g_stateMutex);
    switch (phase) {
        case Phase::ThreadEntered:
            g_threadEntered = true;
            g_guiThreadId = std::this_thread::get_id();
            if (g_shutdownFromThreadEnteredHook) {
                g_stateCv.notify_all();
                lock.unlock();
                Gui::ApplicationPy::shutdownThreadedGui();
                lock.lock();
            }
            break;
        case Phase::BeforeSetupMainWindow:
            g_beforeSetupMainWindow = true;
            if (g_shutdownFromBeforeSetupHook) {
                g_stateCv.notify_all();
                lock.unlock();
                Gui::ApplicationPy::shutdownThreadedGui();
                lock.lock();
            }
            break;
        case Phase::SetupInProgress:
            g_setupInProgress = true;
            break;
        case Phase::EventLoopEntered:
            g_eventLoopEntered = true;
            break;
        case Phase::ShutdownStarted:
            g_shutdownStarted = true;
            g_pythonIntactAtShutdown = Py_IsInitialized() != 0;
            g_released = true;
            if (g_parkBeforeThreadFinish) {
                g_parkAt = Phase::BeforeThreadFinish;
            }
            g_stateCv.notify_all();
            if (g_parkAtShutdownStarted
                && std::this_thread::get_id() == g_guiThreadId) {
                g_parkedAtShutdownStarted = true;
                g_stateCv.notify_all();
                g_stateCv.wait(lock, [] { return g_releaseShutdownStarted; });
            }
            return;
        case Phase::ShutdownWaiting:
            ++g_shutdownWaitingCount;
            break;
        case Phase::JoinCompleted:
            g_joinCompleted = true;
            g_stateCv.notify_all();
            break;
        case Phase::BeforeThreadFinish:
            g_beforeThreadFinish = true;
            break;
        case Phase::ThreadFinished:
            g_threadFinished = true;
            g_pythonIntactAtThreadFinish = Py_IsInitialized() != 0;
            break;
    }

    if (g_park && g_parkAt == phase) {
        g_stateCv.notify_all();
        g_stateCv.wait(lock, [phase] {
            return phase == Phase::BeforeThreadFinish ? g_releaseFinish : g_released;
        });
    }
    g_stateCv.notify_all();
}

template<typename Predicate>
bool waitForState(Predicate predicate, std::chrono::seconds timeout = 10s)
{
    std::unique_lock lock(g_stateMutex);
    return g_stateCv.wait_for(lock, tests::scaledTimeout(timeout), predicate);
}

/**
 * A bounded failure exit keeps a lost shutdown from hanging the test process.
 * The test thread is always joined when the check finishes normally.
 */
class FailureWatchdog
{
public:
    explicit FailureWatchdog(std::chrono::seconds timeout)
        : _thread([this, timeout] {
            std::unique_lock lock(_mutex);
            if (!_cv.wait_for(lock, tests::scaledTimeout(timeout), [this] { return _done; })) {
                std::fputs("threaded GUI shutdown did not complete in time\n", stderr);
                std::_Exit(2);
            }
        })
    {}

    ~FailureWatchdog()
    {
        done();
        if (_thread.joinable()) {
            _thread.join();
        }
    }

    void done()
    {
        {
            std::lock_guard lock(_mutex);
            _done = true;
        }
        _cv.notify_all();
    }

private:
    std::mutex _mutex;
    std::condition_variable _cv;
    bool _done {false};
    std::thread _thread;
};

void startThreadedGuiFromPython()
{
    // Coverage runs this binary without a display; other runners may select
    // xcb explicitly. Set the platform before the worker creates QApplication.
    if (qgetenv("QT_QPA_PLATFORM").isEmpty()) {
        qputenv("QT_QPA_PLATFORM", "offscreen");
    }
    PyObject* args = PyTuple_Pack(1, Py_True);
    if (!args) {
        finish(3);
    }
    PyObject* result = Gui::ApplicationPy::sShowMainWindow(nullptr, args);
    Py_DECREF(args);
    if (!result) {
        PyErr_Print();
        finish(3);
    }
    Py_DECREF(result);
}

}  // namespace

namespace Gui
{
class ApplicationPyTestAccess
{
public:
    static void setThreadedGuiStartupTestHook(void (*hook)(detail::ThreadedGuiStartupPhase))
    {
        ApplicationPy::setThreadedGuiStartupTestHook(hook);
    }
};
}  // namespace Gui


TEST(ThreadedGuiShutdownDeathTest, ShutdownBeforeLaunchRejectsThreadedStart)
{
    ::testing::FLAGS_gtest_death_test_style = "threadsafe";
    ASSERT_EXIT(
        {
            tests::initApplication();
            Gui::Application::initApplication();
            Gui::ApplicationPy::shutdownThreadedGui();

            {
                Base::PyGILStateLocker lock;
                PyObject* args = PyTuple_Pack(1, Py_True);
                if (!args) {
                    finish(3);
                }
                PyObject* result = Gui::ApplicationPy::sShowMainWindow(nullptr, args);
                Py_DECREF(args);
                EXPECT_EQ(result, nullptr);
                EXPECT_TRUE(PyErr_Occurred());
                PyErr_Clear();
            }

            EXPECT_EQ(Gui::Application::Instance, nullptr);
            finish(::testing::Test::HasFailure() ? 1 : 0);
        },
        ::testing::ExitedWithCode(0),
        ""
    );
}

TEST(ThreadedGuiShutdownDeathTest, ShutdownDuringThreadPublicationLeavesJoinableHandle)
{
    ::testing::FLAGS_gtest_death_test_style = "threadsafe";
    ASSERT_EXIT(
        {
            tests::initApplication();
            Gui::Application::initApplication();
            resetState(Phase::ShutdownStarted);
            {
                std::lock_guard lock(g_stateMutex);
                g_shutdownFromThreadEnteredHook = true;
            }
            Gui::ApplicationPyTestAccess::setThreadedGuiStartupTestHook(&onThreadedGuiPhase);

            {
                Base::PyGILStateLocker lock;
                startThreadedGuiFromPython();
            }

            FailureWatchdog watchdog(30s);
            if (!waitForState([] { return g_threadFinished; }, 30s)) {
                std::fputs("thread did not finish after publication shutdown\n", stderr);
                finish(3);
            }

            Gui::ApplicationPy::shutdownThreadedGui();
            const bool joined = waitForState([] { return g_joinCompleted; }, 10s);
            EXPECT_TRUE(joined);
            if (joined) {
                // A second host shutdown must not wait for a completion that
                // was reset after the worker had already finished.
                Gui::ApplicationPy::shutdownThreadedGui();
            }
            watchdog.done();

            EXPECT_TRUE(g_shutdownStarted);
            EXPECT_EQ(Gui::Application::Instance, nullptr);

            Gui::ApplicationPyTestAccess::setThreadedGuiStartupTestHook(nullptr);
            finish(::testing::Test::HasFailure() ? 1 : 0);
        },
        ::testing::ExitedWithCode(0),
        ""
    );
}

TEST(ThreadedGuiShutdownDeathTest, GilHeldWaiterDoesNotBlockWorkerJoin)
{
    ::testing::FLAGS_gtest_death_test_style = "threadsafe";
    ASSERT_EXIT(
        {
            tests::initApplication();
            Gui::Application::initApplication();
            resetState(Phase::SetupInProgress);
            {
                std::lock_guard lock(g_stateMutex);
                g_parkBeforeThreadFinish = true;
            }
            Gui::ApplicationPyTestAccess::setThreadedGuiStartupTestHook(&onThreadedGuiPhase);

            {
                Base::PyGILStateLocker lock;
                startThreadedGuiFromPython();
            }

            if (!waitForState([] { return g_setupInProgress; }, 60s)) {
                std::fputs("threaded GUI did not reach setup\n", stderr);
                finish(3);
            }

            FailureWatchdog watchdog(60s);
            std::atomic<bool> ownerDone {false};
            std::thread owner([&ownerDone] {
                Gui::ApplicationPy::shutdownThreadedGui();
                ownerDone.store(true, std::memory_order_release);
            });

            if (!waitForState([] { return g_shutdownWaitingCount >= 1; }, 30s)) {
                owner.join();
                std::fputs("owner shutdown did not start\n", stderr);
                finish(3);
            }

            std::thread releaseFinish([&watchdog] {
                if (waitForState([] { return g_shutdownWaitingCount >= 2; }, 30s)) {
                    {
                        std::lock_guard lock(g_stateMutex);
                        g_releaseFinish = true;
                    }
                    g_stateCv.notify_all();
                }
            });
            PyGILState_STATE state = PyGILState_Ensure();
            Gui::ApplicationPy::shutdownThreadedGui();
            PyGILState_Release(state);
            owner.join();
            releaseFinish.join();
            watchdog.done();

            EXPECT_TRUE(ownerDone.load(std::memory_order_acquire));
            EXPECT_TRUE(waitForState([] { return g_joinCompleted; }, 10s));
            EXPECT_TRUE(g_threadFinished);
            EXPECT_TRUE(g_shutdownStarted);
            EXPECT_NE(Gui::Application::Instance, nullptr);

            Gui::ApplicationPyTestAccess::setThreadedGuiStartupTestHook(nullptr);
            finish(::testing::Test::HasFailure() ? 1 : 0);
        },
        ::testing::ExitedWithCode(0),
        ""
    );
}

TEST(ThreadedGuiShutdownDeathTest, SelfShutdownHostGapKeepsJoinOwnership)
{
    ::testing::FLAGS_gtest_death_test_style = "threadsafe";
    ASSERT_EXIT(
        {
            tests::initApplication();
            Gui::Application::initApplication();
            resetState(Phase::ShutdownStarted);
            {
                std::lock_guard lock(g_stateMutex);
                g_shutdownFromThreadEnteredHook = true;
                g_parkAtShutdownStarted = true;
            }
            Gui::ApplicationPyTestAccess::setThreadedGuiStartupTestHook(&onThreadedGuiPhase);

            {
                Base::PyGILStateLocker lock;
                startThreadedGuiFromPython();
            }

            if (!waitForState([] { return g_parkedAtShutdownStarted; }, 10s)) {
                std::fputs("GUI self-shutdown did not reach the swap/restore gap\n", stderr);
                finish(3);
            }

            FailureWatchdog watchdog(30s);
            std::atomic<bool> hostDone {false};
            std::thread host([&hostDone] {
                Gui::ApplicationPy::shutdownThreadedGui();
                hostDone.store(true, std::memory_order_release);
            });

            if (!waitForState([] { return g_shutdownWaitingCount >= 1; }, 10s)) {
                {
                    std::lock_guard lock(g_stateMutex);
                    g_releaseShutdownStarted = true;
                }
                g_stateCv.notify_all();
                host.join();
                std::fputs("host shutdown did not enter the wait\n", stderr);
                finish(3);
            }

            {
                std::lock_guard lock(g_stateMutex);
                g_releaseShutdownStarted = true;
            }
            g_stateCv.notify_all();

            // On the rejected head the GUI restores its local handle after the
            // host has already decided to wait, so no caller ever joins. The
            // watchdog bounds this and exits nonzero.
            host.join();
            watchdog.done();

            EXPECT_TRUE(hostDone.load(std::memory_order_acquire));
            EXPECT_TRUE(g_threadFinished);
            EXPECT_TRUE(g_joinCompleted);

            Gui::ApplicationPyTestAccess::setThreadedGuiStartupTestHook(nullptr);
            finish(::testing::Test::HasFailure() ? 1 : 0);
        },
        ::testing::ExitedWithCode(0),
        ""
    );
}

TEST(ThreadedGuiShutdownDeathTest, RegistrationFailureRejectsThreadedStart)
{
    ::testing::FLAGS_gtest_death_test_style = "threadsafe";
    ASSERT_EXIT(
        {
            tests::initApplication();
            Gui::Application::initApplication();

            {
                Base::PyGILStateLocker lock;
                if (PyRun_SimpleString("import sys\nsys.modules['atexit'] = None\n") != 0) {
                    PyErr_Print();
                    finish(3);
                }
                PyObject* args = PyTuple_Pack(1, Py_True);
                if (!args) {
                    finish(3);
                }
                PyObject* result = Gui::ApplicationPy::sShowMainWindow(nullptr, args);
                Py_DECREF(args);
                EXPECT_EQ(result, nullptr);
                EXPECT_TRUE(PyErr_Occurred());
                PyErr_Clear();
            }

            EXPECT_EQ(Gui::Application::Instance, nullptr);
            finish(::testing::Test::HasFailure() ? 1 : 0);
        },
        ::testing::ExitedWithCode(0),
        ""
    );
}

TEST(ThreadedGuiShutdownDeathTest, CleanupJoinsParkedStartupWithGilHeld)
{
    ::testing::FLAGS_gtest_death_test_style = "threadsafe";
    ASSERT_EXIT(
        {
            tests::initApplication();
            Gui::Application::initApplication();
            resetState(Phase::ThreadEntered);
            Gui::ApplicationPyTestAccess::setThreadedGuiStartupTestHook(&onThreadedGuiPhase);

            {
                Base::PyGILStateLocker lock;
                startThreadedGuiFromPython();
            }

            if (!waitForState([] { return g_threadEntered; })) {
                std::fputs("threaded GUI did not start\n", stderr);
                finish(3);
            }

            {
                // While the thread is still parked before Qt, repeated
                // requests must not create a second QApplication.
                Base::PyGILStateLocker lock;
                PyObject* repeatArgs = PyTuple_Pack(1, Py_True);
                if (!repeatArgs) {
                    finish(3);
                }
                PyObject* repeated = Gui::ApplicationPy::sShowMainWindow(nullptr, repeatArgs);
                Py_DECREF(repeatArgs);
                EXPECT_EQ(repeated, Py_None);
                Py_XDECREF(repeated);

                PyObject* nonThreadArgs = PyTuple_New(0);
                if (!nonThreadArgs) {
                    finish(3);
                }
                PyObject* nonThreaded =
                    Gui::ApplicationPy::sShowMainWindow(nullptr, nonThreadArgs);
                Py_DECREF(nonThreadArgs);
                EXPECT_EQ(nonThreaded, Py_None);
                Py_XDECREF(nonThreaded);
            }

            FailureWatchdog watchdog(30s);
            PyGILState_STATE state = PyGILState_Ensure();
            App::CleanupProcess::callCleanup();
            EXPECT_TRUE(Py_IsInitialized());
            EXPECT_TRUE(PyGILState_Check());
            PyGILState_Release(state);
            watchdog.done();

            EXPECT_TRUE(g_shutdownStarted);
            EXPECT_TRUE(g_threadFinished);
            EXPECT_FALSE(g_beforeSetupMainWindow);
            EXPECT_EQ(Gui::Application::Instance, nullptr);
            EXPECT_EQ(Gui::MainWindow::getInstance(), nullptr);

            // A second shutdown has no thread left to join.
            Gui::ApplicationPy::shutdownThreadedGui();

            // A host that calls showMainWindow(True) after shutdown is refused.
            Base::PyGILStateLocker lock;
            PyObject* lateArgs = PyTuple_Pack(1, Py_True);
            if (!lateArgs) {
                finish(3);
            }
            PyObject* late = Gui::ApplicationPy::sShowMainWindow(nullptr, lateArgs);
            Py_DECREF(lateArgs);
            EXPECT_EQ(late, nullptr);
            EXPECT_TRUE(PyErr_Occurred());
            PyErr_Clear();

            Gui::ApplicationPyTestAccess::setThreadedGuiStartupTestHook(nullptr);
            finish(::testing::Test::HasFailure() ? 1 : 0);
        },
        ::testing::ExitedWithCode(0),
        ""
    );
}

TEST(ThreadedGuiShutdownDeathTest, CleanupJoinsParkedStartupAfterQtApplication)
{
    ::testing::FLAGS_gtest_death_test_style = "threadsafe";
    ASSERT_EXIT(
        {
            tests::initApplication();
            Gui::Application::initApplication();
            resetState(Phase::BeforeSetupMainWindow);
            Gui::ApplicationPyTestAccess::setThreadedGuiStartupTestHook(&onThreadedGuiPhase);

            {
                Base::PyGILStateLocker lock;
                startThreadedGuiFromPython();
            }

            if (!waitForState([] { return g_beforeSetupMainWindow; })) {
                std::fputs("threaded GUI did not reach setup admission\n", stderr);
                finish(3);
            }

            FailureWatchdog watchdog(30s);
            PyGILState_STATE state = PyGILState_Ensure();
            App::CleanupProcess::callCleanup();
            EXPECT_TRUE(Py_IsInitialized());
            EXPECT_TRUE(PyGILState_Check());
            PyGILState_Release(state);
            watchdog.done();

            EXPECT_TRUE(g_shutdownStarted);
            EXPECT_TRUE(g_threadFinished);
            EXPECT_EQ(Gui::Application::Instance, nullptr);
            EXPECT_EQ(Gui::MainWindow::getInstance(), nullptr);

            Gui::ApplicationPyTestAccess::setThreadedGuiStartupTestHook(nullptr);
            finish(::testing::Test::HasFailure() ? 1 : 0);
        },
        ::testing::ExitedWithCode(0),
        ""
    );
}

TEST(ThreadedGuiShutdownDeathTest, ThreadedStartupEntersEventLoopBeforeShutdown)
{
    ::testing::FLAGS_gtest_death_test_style = "threadsafe";
    ASSERT_EXIT(
        {
            tests::initApplication();
            Gui::Application::initApplication();
            resetState(Phase::EventLoopEntered);
            Gui::ApplicationPyTestAccess::setThreadedGuiStartupTestHook(&onThreadedGuiPhase);

            {
                Base::PyGILStateLocker lock;
                startThreadedGuiFromPython();
            }

            if (!waitForState([] { return g_eventLoopEntered; }, 60s)) {
                std::fputs("threaded GUI did not enter its event loop\n", stderr);
                finish(3);
            }

            FailureWatchdog watchdog(30s);
            PyGILState_STATE state = PyGILState_Ensure();
            Gui::ApplicationPy::shutdownThreadedGui();
            EXPECT_TRUE(Py_IsInitialized());
            PyGILState_Release(state);
            watchdog.done();

            EXPECT_TRUE(g_shutdownStarted);
            EXPECT_TRUE(g_threadFinished);
            EXPECT_NE(Gui::MainWindow::getInstance(), nullptr);

            Gui::ApplicationPyTestAccess::setThreadedGuiStartupTestHook(nullptr);
            finish(::testing::Test::HasFailure() ? 1 : 0);
        },
        ::testing::ExitedWithCode(0),
        ""
    );
}

TEST(ThreadedGuiShutdownDeathTest, HostFinalizationJoinsParkedStartupBeforePythonEntry)
{
    ::testing::FLAGS_gtest_death_test_style = "threadsafe";
    ASSERT_EXIT(
        {
            Py_Initialize();
            PyObject* moduleDir = PyUnicode_DecodeFSDefault(FREECAD_TEST_PY_MODULE_DIR);
            if (!moduleDir || PyList_Insert(PySys_GetObject("path"), 0, moduleDir) < 0) {
                PyErr_Print();
                finish(3);
            }
            Py_DECREF(moduleDir);
            PyObject* gui = PyImport_ImportModule("FreeCADGui");
            if (!gui) {
                PyErr_Print();
                finish(3);
            }
            Py_DECREF(gui);

            resetState(Phase::ThreadEntered);
            Gui::ApplicationPyTestAccess::setThreadedGuiStartupTestHook(&onThreadedGuiPhase);
            if (PyRun_SimpleString("import FreeCADGui\nFreeCADGui.showMainWindow(True)\n") != 0) {
                PyErr_Print();
                finish(3);
            }

            if (!waitForState([] { return g_threadEntered; })) {
                std::fputs("threaded GUI did not start\n", stderr);
                finish(3);
            }

            FailureWatchdog watchdog(30s);
            const int finalizeResult = Py_FinalizeEx();
            watchdog.done();

            // A missing exit hook must not leave a parked thread behind when
            // the assertion below fails; this call is a no-op after a good exit.
            const bool shutdownDuringFinalize = g_shutdownStarted;
            if (!shutdownDuringFinalize) {
                Gui::ApplicationPy::shutdownThreadedGui();
            }

            EXPECT_EQ(finalizeResult, 0);
            EXPECT_TRUE(shutdownDuringFinalize);
            EXPECT_TRUE(g_threadFinished);
            EXPECT_TRUE(g_pythonIntactAtShutdown);
            EXPECT_TRUE(g_pythonIntactAtThreadFinish);
            EXPECT_FALSE(g_beforeSetupMainWindow);
            EXPECT_FALSE(Py_IsInitialized());

            Gui::ApplicationPyTestAccess::setThreadedGuiStartupTestHook(nullptr);
            finish(::testing::Test::HasFailure() ? 1 : 0);
        },
        ::testing::ExitedWithCode(0),
        ""
    );
}

TEST(ThreadedGuiShutdownDeathTest, ShutdownDuringSetupSkipsEventLoop)
{
    ::testing::FLAGS_gtest_death_test_style = "threadsafe";
    ASSERT_EXIT(
        {
            tests::initApplication();
            Gui::Application::initApplication();
            resetState(Phase::SetupInProgress);
            Gui::ApplicationPyTestAccess::setThreadedGuiStartupTestHook(&onThreadedGuiPhase);

            {
                Base::PyGILStateLocker lock;
                startThreadedGuiFromPython();
            }

            if (!waitForState([] { return g_setupInProgress; }, 60s)) {
                std::fputs("threaded GUI did not reach setup\n", stderr);
                finish(3);
            }

            FailureWatchdog watchdog(30s);
            PyGILState_STATE state = PyGILState_Ensure();
            Gui::ApplicationPy::shutdownThreadedGui();
            EXPECT_TRUE(Py_IsInitialized());
            PyGILState_Release(state);
            watchdog.done();

            EXPECT_TRUE(g_shutdownStarted);
            EXPECT_TRUE(g_threadFinished);
            EXPECT_FALSE(g_eventLoopEntered);
            EXPECT_NE(Gui::MainWindow::getInstance(), nullptr);

            Gui::ApplicationPyTestAccess::setThreadedGuiStartupTestHook(nullptr);
            finish(::testing::Test::HasFailure() ? 1 : 0);
        },
        ::testing::ExitedWithCode(0),
        ""
    );
}

TEST(ThreadedGuiShutdownDeathTest, CleanupWithoutGilJoinsParkedStartup)
{
    ::testing::FLAGS_gtest_death_test_style = "threadsafe";
    ASSERT_EXIT(
        {
            tests::initApplication();
            Gui::Application::initApplication();
            resetState(Phase::ThreadEntered);
            Gui::ApplicationPyTestAccess::setThreadedGuiStartupTestHook(&onThreadedGuiPhase);

            {
                Base::PyGILStateLocker lock;
                startThreadedGuiFromPython();
            }

            if (!waitForState([] { return g_threadEntered; })) {
                std::fputs("threaded GUI did not start\n", stderr);
                finish(3);
            }

            FailureWatchdog watchdog(30s);
            App::CleanupProcess::callCleanup();
            watchdog.done();

            EXPECT_TRUE(g_shutdownStarted);
            EXPECT_TRUE(g_threadFinished);
            EXPECT_FALSE(PyGILState_Check());
            EXPECT_EQ(Gui::Application::Instance, nullptr);

            Gui::ApplicationPyTestAccess::setThreadedGuiStartupTestHook(nullptr);
            finish(::testing::Test::HasFailure() ? 1 : 0);
        },
        ::testing::ExitedWithCode(0),
        ""
    );
}

TEST(ThreadedGuiShutdownDeathTest, ShutdownFromGuiThreadLeavesThreadForHostJoin)
{
    ::testing::FLAGS_gtest_death_test_style = "threadsafe";
    ASSERT_EXIT(
        {
            tests::initApplication();
            Gui::Application::initApplication();
            resetState(Phase::ShutdownStarted);
            g_shutdownFromBeforeSetupHook = true;
            Gui::ApplicationPyTestAccess::setThreadedGuiStartupTestHook(&onThreadedGuiPhase);

            {
                Base::PyGILStateLocker lock;
                startThreadedGuiFromPython();
            }

            if (!waitForState([] { return g_threadFinished; })) {
                std::fputs("threaded GUI did not leave its self shutdown\n", stderr);
                finish(3);
            }

            FailureWatchdog watchdog(30s);
            Gui::ApplicationPy::shutdownThreadedGui();
            watchdog.done();

            EXPECT_TRUE(g_shutdownStarted);
            EXPECT_TRUE(g_threadFinished);
            EXPECT_EQ(Gui::Application::Instance, nullptr);

            Gui::ApplicationPyTestAccess::setThreadedGuiStartupTestHook(nullptr);
            finish(::testing::Test::HasFailure() ? 1 : 0);
        },
        ::testing::ExitedWithCode(0),
        ""
    );
}

TEST(ThreadedGuiShutdownDeathTest, ConcurrentShutdownCallersWaitForThreadFinish)
{
    ::testing::FLAGS_gtest_death_test_style = "threadsafe";
    ASSERT_EXIT(
        {
            tests::initApplication();
            Gui::Application::initApplication();
            resetState(Phase::ThreadEntered);
            {
                std::lock_guard lock(g_stateMutex);
                g_parkBeforeThreadFinish = true;
            }
            Gui::ApplicationPyTestAccess::setThreadedGuiStartupTestHook(&onThreadedGuiPhase);

            {
                Base::PyGILStateLocker lock;
                startThreadedGuiFromPython();
            }

            if (!waitForState([] { return g_threadEntered; })) {
                std::fputs("threaded GUI did not start\n", stderr);
                finish(3);
            }

            FailureWatchdog watchdog(60s);
            std::atomic<int> returned {0};
            std::vector<std::thread> callers;
            for (int index = 0; index < 3; ++index) {
                callers.emplace_back([&returned] {
                    Gui::ApplicationPy::shutdownThreadedGui();
                    returned.fetch_add(1, std::memory_order_release);
                });
            }

            const bool allWaiting = waitForState([] { return g_shutdownWaitingCount >= 3; }, 30s);
            if (!allWaiting) {
                {
                    std::lock_guard lock(g_stateMutex);
                    g_releaseFinish = true;
                }
                g_stateCv.notify_all();
                for (auto& caller : callers) {
                    if (caller.joinable()) {
                        caller.join();
                    }
                }
                std::fputs("concurrent shutdown callers did not all wait\n", stderr);
                finish(3);
            }

            // Every caller must still be blocked while the GUI thread is
            // parked before it records completion.
            EXPECT_EQ(returned.load(std::memory_order_acquire), 0);
            EXPECT_TRUE(waitForState([] { return g_beforeThreadFinish; }));

            {
                std::lock_guard lock(g_stateMutex);
                g_releaseFinish = true;
            }
            g_stateCv.notify_all();
            for (auto& caller : callers) {
                caller.join();
            }

            EXPECT_TRUE(waitForState([] { return g_threadFinished; }));
            EXPECT_TRUE(waitForState([] { return g_joinCompleted; }, 10s));
            EXPECT_EQ(returned.load(std::memory_order_acquire), 3);
            EXPECT_TRUE(g_shutdownStarted);
            watchdog.done();

            Gui::ApplicationPyTestAccess::setThreadedGuiStartupTestHook(nullptr);
            finish(::testing::Test::HasFailure() ? 1 : 0);
        },
        ::testing::ExitedWithCode(0),
        ""
    );
}

TEST(ThreadedGuiShutdown, ParkedStartupAfterQtApplicationIsJoined)
{
    tests::initApplication();
    Gui::Application::initApplication();
    resetState(Phase::BeforeSetupMainWindow);
    Gui::ApplicationPyTestAccess::setThreadedGuiStartupTestHook(&onThreadedGuiPhase);

    {
        Base::PyGILStateLocker lock;
        startThreadedGuiFromPython();
    }

    if (!waitForState([] { return g_beforeSetupMainWindow; })) {
        FAIL() << "threaded GUI did not reach setup admission";
        return;
    }

    FailureWatchdog watchdog(30s);
    PyGILState_STATE state = PyGILState_Ensure();
    Gui::ApplicationPy::shutdownThreadedGui();
    EXPECT_TRUE(Py_IsInitialized());
    EXPECT_TRUE(PyGILState_Check());
    PyGILState_Release(state);
    watchdog.done();

    EXPECT_TRUE(g_shutdownStarted);
    EXPECT_TRUE(g_threadFinished);
    EXPECT_EQ(Gui::Application::Instance, nullptr);
    EXPECT_EQ(Gui::MainWindow::getInstance(), nullptr);

    // A second shutdown has no thread left to join.
    Gui::ApplicationPy::shutdownThreadedGui();

    // A host that calls showMainWindow(True) after shutdown is refused.
    {
        Base::PyGILStateLocker lock;
        PyObject* lateArgs = PyTuple_Pack(1, Py_True);
        ASSERT_NE(lateArgs, nullptr);
        PyObject* late = Gui::ApplicationPy::sShowMainWindow(nullptr, lateArgs);
        Py_DECREF(lateArgs);
        EXPECT_EQ(late, nullptr);
        EXPECT_TRUE(PyErr_Occurred());
        PyErr_Clear();
    }

    Gui::ApplicationPyTestAccess::setThreadedGuiStartupTestHook(nullptr);
}

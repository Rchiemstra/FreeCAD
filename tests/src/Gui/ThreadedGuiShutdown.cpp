// SPDX-License-Identifier: LGPL-2.1-or-later

#include <Python.h>
#include <gtest/gtest.h>

#include <App/Application.h>
#include <App/CleanupProcess.h>
#include <Base/Interpreter.h>
#include <Gui/Application.h>
#include <Gui/ApplicationPy.h>
#include <Gui/MainWindow.h>
#include <src/App/InitApplication.h>

#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <thread>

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
bool g_shutdownFromBeforeSetupHook = false;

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
    g_shutdownFromBeforeSetupHook = false;
}

void onThreadedGuiPhase(Phase phase)
{
    std::unique_lock lock(g_stateMutex);
    switch (phase) {
        case Phase::ThreadEntered:
            g_threadEntered = true;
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
            g_released = true;
            g_stateCv.notify_all();
            return;
        case Phase::ThreadFinished:
            g_threadFinished = true;
            break;
    }

    if (g_park && g_parkAt == phase) {
        g_stateCv.notify_all();
        g_stateCv.wait(lock, [] { return g_released; });
    }
    g_stateCv.notify_all();
}

template<typename Predicate>
bool waitForState(Predicate predicate, std::chrono::seconds timeout = 10s)
{
    std::unique_lock lock(g_stateMutex);
    return g_stateCv.wait_for(lock, timeout, predicate);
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
            if (!_cv.wait_for(lock, timeout, [this] { return _done; })) {
                std::fputs("threaded GUI shutdown did not complete in time\n", stderr);
                finish(2);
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


TEST(ThreadedGuiShutdownDeathTest, CleanupJoinsParkedStartupWithGilHeld)
{
    ::testing::FLAGS_gtest_death_test_style = "threadsafe";
    ASSERT_EXIT(
        {
            qputenv("QT_QPA_PLATFORM", "offscreen");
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
            qputenv("QT_QPA_PLATFORM", "offscreen");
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
            qputenv("QT_QPA_PLATFORM", "offscreen");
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
            qputenv("QT_QPA_PLATFORM", "offscreen");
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
            qputenv("QT_QPA_PLATFORM", "offscreen");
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
            qputenv("QT_QPA_PLATFORM", "offscreen");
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
            qputenv("QT_QPA_PLATFORM", "offscreen");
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

TEST(ThreadedGuiShutdown, ParkedStartupAfterQtApplicationIsJoined)
{
    qputenv("QT_QPA_PLATFORM", "offscreen");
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


// SPDX-License-Identifier: LGPL-2.1-or-later

#include <Python.h>
#include <gtest/gtest.h>

#include <App/Application.h>
#include <App/CleanupProcess.h>
#include <App/Document.h>
#include <App/DocumentExecutionLane.h>
#include <App/DocumentWouldBlock.h>
#include <App/MainThreadSignal.h>
#include <Base/Exception.h>
#include <Base/Interpreter.h>
#include <Gui/Application.h>
#include <Gui/GuiPythonGate.h>
#include <src/App/InitApplication.h>

#include "MainThreadHooks.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <optional>
#include <thread>

using namespace std::chrono_literals;

namespace
{

bool testIsMainThread()
{
    return true;
}

void testInvokeOnMain(std::function<void()>&& fn, bool /*blocking*/)
{
    fn();
}

class GuiPythonGateTest : public ::testing::Test
{
protected:
    void SetUp() override
    {
        tests::initApplication();
        _hooks.emplace(&testIsMainThread, &testInvokeOnMain);
        _document = App::GetApplication().newDocument("GuiPythonGate");
        ASSERT_NE(_document, nullptr);
    }

    void TearDown() override
    {
        App::GetApplication().closeDocument("GuiPythonGate");
        _hooks.reset();
    }

    App::Document* _document {nullptr};
    std::optional<tests::ScopedMainThreadHooks> _hooks;
};

// Holds the GIL on a worker thread until released. The constructor waits until
// the worker really owns the GIL; otherwise tryAdmit() could run first, find
// the GIL free and admit the callback (flaky under CI load).
class GilHolderThread
{
public:
    GilHolderThread()
        : _thread([this] {
            Base::PyGILStateLocker lock;
            _held.store(true, std::memory_order_release);
            while (!_release.load(std::memory_order_acquire)) {
                std::this_thread::sleep_for(1ms);
            }
        })
    {
        const auto deadline = std::chrono::steady_clock::now() + 10s;
        while (!holding() && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(1ms);
        }
    }

    ~GilHolderThread()
    {
        release();
    }

    GilHolderThread(const GilHolderThread&) = delete;
    GilHolderThread& operator=(const GilHolderThread&) = delete;

    bool holding() const
    {
        return _held.load(std::memory_order_acquire);
    }

    void release()
    {
        _release.store(true, std::memory_order_release);
        if (_thread.joinable()) {
            _thread.join();
        }
    }

private:
    std::atomic<bool> _held {false};
    std::atomic<bool> _release {false};
    std::thread _thread;  // last: the flags must exist before the worker starts
};

// The pump defers while the GIL or a document lane is momentarily busy on
// another thread of the test process; production retries on its next scheduled
// pump, so the tests retry within a bounded window instead of pumping once.
std::size_t pumpQueuedCallbacksWithinDeadline()
{
    std::size_t pumped = 0;
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while ((pumped += Gui::GuiPythonGate::pumpQueuedCallbacks()) == 0
           && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(1ms);
    }
    return pumped;
}

}  // namespace

TEST_F(GuiPythonGateTest, NonModelCallbackQueuesWhenGilIsHeldElsewhere)
{
    std::atomic<bool> ran {false};
    GilHolderThread holder;
    ASSERT_TRUE(holder.holding());

    const auto outcome = Gui::GuiPythonGate::tryAdmit(
        Gui::GuiPythonGateCallbackKind::NonModel,
        [&ran] { ran.store(true, std::memory_order_relaxed); });
    EXPECT_TRUE(outcome.queued());

    holder.release();

    EXPECT_GE(pumpQueuedCallbacksWithinDeadline(), 1U);
    EXPECT_TRUE(ran.load(std::memory_order_relaxed));
}

TEST_F(GuiPythonGateTest, ModelTouchingRejectsWhenGilIsBusy)
{
    GilHolderThread holder;
    ASSERT_TRUE(holder.holding());

    const auto outcome = Gui::GuiPythonGate::tryAdmit(
        Gui::GuiPythonGateCallbackKind::ModelTouching,
        [] {},
        _document);
    EXPECT_EQ(outcome.result, Gui::GuiPythonGateAdmissionResult::RejectedGilBusy);
}

TEST_F(GuiPythonGateTest, ClosePolicyNeverTerminatesLaneThread)
{
    EXPECT_TRUE(App::DocumentExecutionClosePolicy::laneThreadTerminationIsForbidden());
    EXPECT_EQ(App::DocumentExecutionClosePolicy::recommendedActionWhileLaneBusy(false),
              App::DocumentExecutionClosePolicy::UnresponsiveLaneAction::KeepWaiting);
    EXPECT_EQ(App::DocumentExecutionClosePolicy::recommendedActionWhileLaneBusy(true),
              App::DocumentExecutionClosePolicy::UnresponsiveLaneAction::RequestProcessExit);
    EXPECT_NE(App::DocumentExecutionClosePolicy::unresponsiveLaneGuidance(), nullptr);
}

TEST_F(GuiPythonGateTest, ObserverEventsEnqueueWithoutLiveModelReferences)
{
    Gui::GuiPythonObserverValueEvent event;
    event.document = *_document->collaborationRevisions().documentIdentity();
    event.observerToken = "observer-1";
    event.eventKind = "ObjectCreated";
    event.payloadJson = "{\"name\":\"Box\"}";
    Gui::GuiPythonGate::enqueueObserverValueEvent(std::move(event));
    EXPECT_GE(pumpQueuedCallbacksWithinDeadline(), 1U);
}

TEST_F(GuiPythonGateTest, ProbeShutdownAtExitRegistrationIsRepeatable)
{
    Gui::GuiPythonGate::registerProbeShutdownAtExit();
    EXPECT_TRUE(Py_IsInitialized());
}

TEST_F(GuiPythonGateTest, ProbeShutdownRegistrationReportsImportFailure)
{
    Base::PyGILStateLocker lock;
    ASSERT_EQ(PyRun_SimpleString("import sys; sys.modules['atexit'] = None"), 0);
    bool threw = false;
    try {
        Gui::GuiPythonGate::registerProbeShutdownAtExit();
    }
    catch (const Base::PyException&) {
        threw = true;
    }
    EXPECT_TRUE(threw);
    ASSERT_EQ(PyRun_SimpleString("import sys; del sys.modules['atexit']"), 0);
    ASSERT_EQ(PyRun_SimpleString("import atexit"), 0);
}

TEST_F(GuiPythonGateTest, ProbeShutdownRegistrationReportsRegisterFailure)
{
    Base::PyGILStateLocker lock;
    ASSERT_EQ(
        PyRun_SimpleString(
            "import atexit; atexit._cez_register = atexit.register; atexit.register = None"
        ),
        0
    );
    bool threw = false;
    try {
        Gui::GuiPythonGate::registerProbeShutdownAtExit();
    }
    catch (const Base::PyException&) {
        threw = true;
    }
    EXPECT_TRUE(threw);
    ASSERT_EQ(
        PyRun_SimpleString(
            "import atexit; atexit.register = atexit._cez_register; del atexit._cez_register"
        ),
        0
    );
}

namespace
{

std::mutex probeShutdownMutex;
std::condition_variable probeShutdownCv;
bool probeParked = false;
bool allowProbeEntry = false;
bool probeShutdownStarted = false;
bool probeEntered = false;
bool probeReleased = false;

void resetProbeShutdownState()
{
    std::lock_guard lock(probeShutdownMutex);
    probeParked = false;
    allowProbeEntry = false;
    probeShutdownStarted = false;
    probeEntered = false;
    probeReleased = false;
}

void onProbeShutdown(Gui::detail::GilProbeTestPhase phase)
{
    std::unique_lock lock(probeShutdownMutex);
    switch (phase) {
        case Gui::detail::GilProbeTestPhase::BeforeAcquire:
            probeParked = true;
            probeShutdownCv.notify_all();
            // The pass depends on this notification, not on a timeout. The
            // timeout only keeps a regression from hanging the test process.
            probeShutdownCv.wait(lock, [] { return allowProbeEntry; });
            probeEntered = Py_IsInitialized();
            break;
        case Gui::detail::GilProbeTestPhase::Released:
            probeReleased = true;
            probeShutdownCv.notify_all();
            break;
        case Gui::detail::GilProbeTestPhase::BeforeAdmit:
            break;
        case Gui::detail::GilProbeTestPhase::ShutdownStarted:
            probeShutdownStarted = true;
            allowProbeEntry = true;
            probeShutdownCv.notify_all();
            break;
    }
}

template<typename Predicate>
bool waitForProbeShutdown(Predicate predicate)
{
    std::unique_lock lock(probeShutdownMutex);
    return probeShutdownCv.wait_for(lock, std::chrono::seconds(10), predicate);
}

void failIfShutdownHangs(std::atomic<bool>& finished)
{
    std::unique_lock lock(probeShutdownMutex);
    if (!probeShutdownCv.wait_for(
            lock,
            std::chrono::seconds(30),
            [&finished] { return finished.load(std::memory_order_acquire); }
        )) {
        std::fputs("probe shutdown did not complete within 30 seconds\n", stderr);
        std::_Exit(2);
    }
}

}  // namespace

namespace Gui
{
class GuiPythonGateTestAccess
{
public:
    static void setProbeTestHook(void (*hook)(detail::GilProbeTestPhase))
    {
        GuiPythonGate::setProbeTestHook(hook);
    }

    static PyObject* invokeProbeShutdownAtExit()
    {
        return GuiPythonGate::invokeProbeShutdownAtExitForTest();
    }

    static void setProbeTestTimeout(std::chrono::milliseconds timeout)
    {
        GuiPythonGate::setProbeTestTimeout(timeout);
    }
};
}  // namespace Gui

TEST(GuiPythonGateShutdownDeathTest, CleanupJoinsParkedProbeWithGilHeld)
{
    ::testing::FLAGS_gtest_death_test_style = "threadsafe";
    ASSERT_EXIT(
        {
            tests::initApplication();
            tests::ScopedMainThreadHooks hooks(&testIsMainThread, &testInvokeOnMain);
            Gui::Application::initApplication();
            resetProbeShutdownState();
            Gui::GuiPythonGateTestAccess::setProbeTestHook(&onProbeShutdown);

            const auto timedOut = Gui::GuiPythonGate::tryAdmit(
                Gui::GuiPythonGateCallbackKind::ModelTouching,
                [] {}
            );
            EXPECT_EQ(timedOut.result, Gui::GuiPythonGateAdmissionResult::RejectedGilBusy);
            EXPECT_TRUE(waitForProbeShutdown([] { return probeParked; }));

            // Hold the GIL across the cleanup hook. Application::destruct
            // reaches the same helper with the interpreter still alive.
            PyGILState_STATE state = PyGILState_Ensure();
            EXPECT_TRUE(PyGILState_Check());

            std::atomic<bool> finished {false};
            std::thread watchdog([&finished] { failIfShutdownHangs(finished); });
            App::CleanupProcess::callCleanup();
            finished.store(true, std::memory_order_release);
            probeShutdownCv.notify_all();
            watchdog.join();

            EXPECT_TRUE(probeShutdownStarted);
            EXPECT_TRUE(probeEntered);
            EXPECT_TRUE(probeReleased);
            EXPECT_TRUE(Py_IsInitialized());
            EXPECT_TRUE(PyGILState_Check());
            if (::testing::Test::HasFailure()) {
                std::fprintf(
                    stderr,
                    "cleanup shutdown: started=%d entered=%d released=%d initialized=%d\n",
                    probeShutdownStarted,
                    probeEntered,
                    probeReleased,
                    Py_IsInitialized()
                );
            }
            PyGILState_Release(state);

            const auto late = Gui::GuiPythonGate::tryAdmit(
                Gui::GuiPythonGateCallbackKind::ModelTouching,
                [] {}
            );
            EXPECT_EQ(late.result, Gui::GuiPythonGateAdmissionResult::RejectedGilBusy);
            Gui::GuiPythonGate::shutdownProbeService();
            Gui::GuiPythonGateTestAccess::setProbeTestHook(nullptr);
            {
                PyGILState_STATE atExitState = PyGILState_Ensure();
                PyObject* none = Gui::GuiPythonGateTestAccess::invokeProbeShutdownAtExit();
                EXPECT_NE(none, nullptr);
                Py_XDECREF(none);
                PyGILState_Release(atExitState);
            }
            // Normal exit flushes the coverage counters for this process; this
            // test only runs in its own child and never finalizes Python.
            std::exit(::testing::Test::HasFailure() ? 1 : 0);
        },
        ::testing::ExitedWithCode(0),
        ""
    );
}

namespace
{
std::mutex lateAdmitMutex;
std::condition_variable lateAdmitCv;
bool probeAtAdmit = false;
bool lateShutdownStarted = false;

void onLateAdmitProbe(Gui::detail::GilProbeTestPhase phase)
{
    std::unique_lock lock(lateAdmitMutex);
    if (phase == Gui::detail::GilProbeTestPhase::BeforeAdmit) {
        probeAtAdmit = true;
        lateAdmitCv.notify_all();
        lateAdmitCv.wait(lock, [] { return lateShutdownStarted; });
    }
    else if (phase == Gui::detail::GilProbeTestPhase::ShutdownStarted) {
        lateShutdownStarted = true;
        lateAdmitCv.notify_all();
    }
}
}  // namespace

TEST(GuiPythonGateShutdownDeathTest, LateAdmissionAfterShutdownIsRefused)
{
    ::testing::FLAGS_gtest_death_test_style = "threadsafe";
    ASSERT_EXIT(
        {
            tests::initApplication();
            tests::ScopedMainThreadHooks hooks(&testIsMainThread, &testInvokeOnMain);
            Gui::Application::initApplication();
            {
                std::lock_guard lock(lateAdmitMutex);
                probeAtAdmit = false;
                lateShutdownStarted = false;
            }
            Gui::GuiPythonGateTestAccess::setProbeTestHook(&onLateAdmitProbe);

            std::thread shutdownThread([] {
                std::unique_lock lock(lateAdmitMutex);
                lateAdmitCv.wait(lock, [] { return probeAtAdmit; });
                lock.unlock();
                Gui::GuiPythonGate::shutdownProbeService();
            });
            const auto outcome = Gui::GuiPythonGate::tryAdmit(
                Gui::GuiPythonGateCallbackKind::ModelTouching,
                [] {}
            );
            EXPECT_EQ(outcome.result, Gui::GuiPythonGateAdmissionResult::RejectedGilBusy);
            shutdownThread.join();
            EXPECT_TRUE(lateShutdownStarted);
            Gui::GuiPythonGateTestAccess::setProbeTestHook(nullptr);
            std::exit(::testing::Test::HasFailure() ? 1 : 0);
        },
        ::testing::ExitedWithCode(0),
        ""
    );
}

namespace
{
std::mutex pendingProbeMutex;
std::condition_variable pendingProbeCv;
bool pendingProbeParked = false;
bool pendingProbeRelease = false;

void onPendingProbeShutdown(Gui::detail::GilProbeTestPhase phase)
{
    std::unique_lock lock(pendingProbeMutex);
    if (phase == Gui::detail::GilProbeTestPhase::BeforeAcquire) {
        pendingProbeParked = true;
        pendingProbeCv.notify_all();
        pendingProbeCv.wait(lock, [] { return pendingProbeRelease; });
    }
    else if (phase == Gui::detail::GilProbeTestPhase::ShutdownStarted) {
        pendingProbeRelease = true;
        pendingProbeCv.notify_all();
    }
}
}  // namespace

TEST(GuiPythonGateShutdownDeathTest, ShutdownWakesPendingProbe)
{
    ::testing::FLAGS_gtest_death_test_style = "threadsafe";
    ASSERT_EXIT(
        {
            tests::initApplication();
            tests::ScopedMainThreadHooks hooks(&testIsMainThread, &testInvokeOnMain);
            Gui::Application::initApplication();
            {
                std::lock_guard lock(pendingProbeMutex);
                pendingProbeParked = false;
                pendingProbeRelease = false;
            }
            // A long test-only deadline keeps the wait deterministic while the
            // helper is parked; shutdown, not the deadline, must wake it.
            Gui::GuiPythonGateTestAccess::setProbeTestTimeout(std::chrono::seconds(5));
            Gui::GuiPythonGateTestAccess::setProbeTestHook(&onPendingProbeShutdown);

            std::thread shutdownThread([] {
                std::unique_lock lock(pendingProbeMutex);
                pendingProbeCv.wait(lock, [] { return pendingProbeParked; });
                lock.unlock();
                Gui::GuiPythonGate::shutdownProbeService();
            });
            const auto outcome = Gui::GuiPythonGate::tryAdmit(
                Gui::GuiPythonGateCallbackKind::ModelTouching,
                [] {}
            );
            EXPECT_EQ(outcome.result, Gui::GuiPythonGateAdmissionResult::RejectedGilBusy);
            shutdownThread.join();
            EXPECT_TRUE(pendingProbeRelease);
            Gui::GuiPythonGateTestAccess::setProbeTestHook(nullptr);
            std::exit(::testing::Test::HasFailure() ? 1 : 0);
        },
        ::testing::ExitedWithCode(0),
        ""
    );
}

TEST(GuiPythonGateShutdownDeathTest, HostFinalizationJoinsParkedProbe)
{
    ::testing::FLAGS_gtest_death_test_style = "threadsafe";
    ASSERT_EXIT(
        {
            Py_Initialize();
            PyObject* moduleDir = PyUnicode_DecodeFSDefault(FREECAD_TEST_PY_MODULE_DIR);
            if (!moduleDir || PyList_Insert(PySys_GetObject("path"), 0, moduleDir) < 0) {
                PyErr_Print();
                std::_Exit(3);
            }
            Py_DECREF(moduleDir);
            PyObject* gui = PyImport_ImportModule("FreeCADGui");
            if (!gui) {
                PyErr_Print();
                std::_Exit(3);
            }
            Py_DECREF(gui);
            tests::ScopedMainThreadHooks hooks(&testIsMainThread, &testInvokeOnMain);
            resetProbeShutdownState();
            Gui::GuiPythonGateTestAccess::setProbeTestHook(&onProbeShutdown);

            PyThreadState* saved = PyEval_SaveThread();
            const auto timedOut = Gui::GuiPythonGate::tryAdmit(
                Gui::GuiPythonGateCallbackKind::ModelTouching,
                [] {}
            );
            PyEval_RestoreThread(saved);
            EXPECT_EQ(timedOut.result, Gui::GuiPythonGateAdmissionResult::RejectedGilBusy);
            EXPECT_TRUE(waitForProbeShutdown([] { return probeParked; }));

            std::atomic<bool> finished {false};
            std::thread watchdog([&finished] { failIfShutdownHangs(finished); });
            EXPECT_EQ(Py_FinalizeEx(), 0);
            finished.store(true, std::memory_order_release);
            probeShutdownCv.notify_all();
            watchdog.join();

            EXPECT_TRUE(probeShutdownStarted);
            EXPECT_TRUE(probeEntered);
            EXPECT_TRUE(probeReleased);
            EXPECT_FALSE(Py_IsInitialized());
            if (::testing::Test::HasFailure()) {
                std::fprintf(
                    stderr,
                    "finalize shutdown: started=%d entered=%d released=%d initialized=%d\n",
                    probeShutdownStarted,
                    probeEntered,
                    probeReleased,
                    Py_IsInitialized()
                );
            }
            Gui::GuiPythonGate::shutdownProbeService();
            Gui::GuiPythonGate::registerProbeShutdownAtExit();
            std::exit(::testing::Test::HasFailure() ? 1 : 0);
        },
        ::testing::ExitedWithCode(0),
        ""
    );
}

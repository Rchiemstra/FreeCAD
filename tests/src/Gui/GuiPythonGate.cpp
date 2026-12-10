// SPDX-License-Identifier: LGPL-2.1-or-later

#include <gtest/gtest.h>

#include <App/Application.h>
#include <App/Document.h>
#include <App/DocumentExecutionLane.h>
#include <App/DocumentWouldBlock.h>
#include <App/MainThreadSignal.h>
#include <Base/Interpreter.h>
#include <Gui/Application.h>
#include <Gui/GuiPythonGate.h>
#include <Gui/MainWindow.h>
#include <src/App/InitApplication.h>

#include "MainThreadHooks.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <optional>
#include <thread>

using namespace std::chrono_literals;

namespace Gui
{
class GuiPythonGateTestAccess
{
public:
    static void setProbeHook(
        void (*hook)(detail::GilProbePhase),
        std::chrono::milliseconds timeout = 2ms)
    {
        GuiPythonGate::setProbeHook(hook, timeout);
    }
};
}  // namespace Gui

namespace Base
{
class PyGILStateReleaseTestAccess
{
public:
    static void setYieldWaitHook(void (*hook)())
    {
        PyGILStateRelease::setYieldWaitHook(hook);
    }

    static void setBeforeRestoreHook(void (*hook)())
    {
        PyGILStateRelease::setBeforeRestoreHook(hook);
    }
};
}  // namespace Base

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
        // A previous test may have created Gui::Application without a main
        // window. This test creates a main document, whose default 3D view is
        // created through the main window; without one the application
        // dereferences a null window.
        if (Gui::Application::Instance && !Gui::MainWindow::getInstance()) {
            new Gui::MainWindow();
        }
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

namespace
{
std::mutex handoffMutex;
std::condition_variable handoffCv;
bool workerDetached = false;
bool restoreRequested = false;
bool yieldWaitObserved = false;
bool workerRestored = false;
bool releaseWorker = false;

void onReleaseYieldWait()
{
    std::lock_guard lock(handoffMutex);
    yieldWaitObserved = true;
    handoffCv.notify_all();
}

void onHandoffProbe(Gui::detail::GilProbePhase phase)
{
    std::unique_lock lock(handoffMutex);
    if (phase == Gui::detail::GilProbePhase::Released) {
        // The probe has dropped the interpreter. Let the worker restore now:
        // on a regression it takes the GIL before the GUI's own Ensure.
        restoreRequested = true;
        handoffCv.notify_all();
        handoffCv.wait_for(lock, 5s, [] { return yieldWaitObserved || workerRestored; });
    }
    else if (phase == Gui::detail::GilProbePhase::BeforeAcquire && workerRestored) {
        // A regression would block the GUI here. Release the worker so the
        // test reports the promptness failure instead of hanging the suite.
        releaseWorker = true;
        handoffCv.notify_all();
    }
}
}  // namespace

TEST_F(GuiPythonGateTest, RestoringWorkerYieldsToGuiAfterProbe)
{
    {
        std::lock_guard lock(handoffMutex);
        workerDetached = false;
        restoreRequested = false;
        yieldWaitObserved = false;
        workerRestored = false;
        releaseWorker = false;
    }
    std::thread worker([] {
        Base::PyGILStateLocker gil;
        {
            Base::PyGILStateRelease release;
            std::unique_lock lock(handoffMutex);
            workerDetached = true;
            handoffCv.notify_all();
            handoffCv.wait(lock, [] { return restoreRequested || releaseWorker; });
        }
        std::unique_lock lock(handoffMutex);
        workerRestored = true;
        handoffCv.notify_all();
        handoffCv.wait(lock, [] { return releaseWorker; });
    });
    struct StopWorker
    {
        std::thread& worker;
        ~StopWorker()
        {
            Gui::GuiPythonGateTestAccess::setProbeHook(nullptr);
            Base::PyGILStateReleaseTestAccess::setYieldWaitHook(nullptr);
            {
                std::lock_guard lock(handoffMutex);
                restoreRequested = true;
                releaseWorker = true;
                handoffCv.notify_all();
            }
            if (worker.joinable()) {
                worker.join();
            }
        }
    } stop {worker};

    {
        std::unique_lock lock(handoffMutex);
        ASSERT_TRUE(handoffCv.wait_for(lock, 5s, [] { return workerDetached; }));
    }

    Base::PyGILStateReleaseTestAccess::setYieldWaitHook(&onReleaseYieldWait);
    Gui::GuiPythonGateTestAccess::setProbeHook(&onHandoffProbe, 5s);

    bool ranBeforeRestore = false;
    const auto outcome = Gui::GuiPythonGate::tryAdmit(
        Gui::GuiPythonGateCallbackKind::ModelTouching,
        [&ranBeforeRestore] {
            std::lock_guard lock(handoffMutex);
            // Snapshot while this thread still owns the GIL. The worker can
            // only restore after this admission releases the handoff.
            ranBeforeRestore = yieldWaitObserved && !workerRestored;
        },
        _document
    );

    bool sawYield = false;
    bool sawRestore = false;
    {
        std::lock_guard lock(handoffMutex);
        sawYield = yieldWaitObserved;
        sawRestore = workerRestored;
        releaseWorker = true;
        handoffCv.notify_all();
    }
    EXPECT_EQ(outcome.result, Gui::GuiPythonGateAdmissionResult::Executed);
    EXPECT_TRUE(ranBeforeRestore) << "yielded=" << sawYield << " restored=" << sawRestore;
}


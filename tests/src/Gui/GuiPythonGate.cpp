// SPDX-License-Identifier: LGPL-2.1-or-later

#include <gtest/gtest.h>

#include <App/Application.h>
#include <App/Document.h>
#include <App/DocumentExecutionLane.h>
#include <App/DocumentWouldBlock.h>
#include <App/MainThreadSignal.h>
#include <Base/Interpreter.h>
#include <Gui/GuiPythonGate.h>
#include <src/App/InitApplication.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>

#include <QApplication>
#include <QCoreApplication>
#include <QEventLoop>

using namespace std::chrono_literals;

namespace Gui
{
class GuiPythonGateTestAccess
{
public:
    static void setHook(void (*hook)())
    {
        GuiPythonGate::setPostProbeHook(hook);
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
        App::MainThreadSignalConfig::setHooks(&testIsMainThread, &testInvokeOnMain);
        _document = App::GetApplication().newDocument("GuiPythonGate");
        ASSERT_NE(_document, nullptr);
    }

    void TearDown() override
    {
        App::GetApplication().closeDocument("GuiPythonGate");
        App::MainThreadSignalConfig::setHooks(nullptr, nullptr);
    }

    App::Document* _document {nullptr};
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
bool yielded = false;
bool restored = false;
bool releaseWorker = false;

void onReleaseYieldWait()
{
    std::lock_guard lock(handoffMutex);
    yielded = true;
    handoffCv.notify_all();
}

void onPostProbe()
{
    std::unique_lock lock(handoffMutex);
    restoreRequested = true;
    handoffCv.notify_all();
    handoffCv.wait_for(lock, 2s, [] { return yielded || restored; });
}
}  // namespace

TEST_F(GuiPythonGateTest, RestoringWorkerYieldsToGuiAfterProbe)
{
    {
        std::lock_guard lock(handoffMutex);
        workerDetached = false;
        restoreRequested = false;
        yielded = false;
        restored = false;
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
        restored = true;
        handoffCv.notify_all();
        handoffCv.wait(lock, [] { return releaseWorker; });
    });
    std::thread watchdog([] {
        std::unique_lock lock(handoffMutex);
        if (!handoffCv.wait_for(lock, 3s, [] { return releaseWorker; })) {
            releaseWorker = true;
            handoffCv.notify_all();
        }
    });
    struct StopThreads
    {
        std::thread& worker;
        std::thread& watchdog;
        ~StopThreads()
        {
            {
                std::lock_guard lock(handoffMutex);
                restoreRequested = true;
                releaseWorker = true;
                handoffCv.notify_all();
            }
            Gui::GuiPythonGateTestAccess::setHook(nullptr);
            Base::PyGILStateReleaseTestAccess::setYieldWaitHook(nullptr);
            if (worker.joinable()) {
                worker.join();
            }
            if (watchdog.joinable()) {
                watchdog.join();
            }
        }
    } stop {worker, watchdog};
    {
        std::unique_lock lock(handoffMutex);
        ASSERT_TRUE(handoffCv.wait_for(lock, 5s, [] { return workerDetached; }));
    }

    Base::PyGILStateReleaseTestAccess::setYieldWaitHook(&onReleaseYieldWait);
    Gui::GuiPythonGateTestAccess::setHook(&onPostProbe);
    bool ranBeforeRestore = false;
    const auto outcome = Gui::GuiPythonGate::tryAdmit(
        Gui::GuiPythonGateCallbackKind::ModelTouching,
        [&] {
            std::lock_guard lock(handoffMutex);
            // Snapshot while this thread still owns the GIL. The worker can
            // finish restoring as soon as the admission reservation drops.
            ranBeforeRestore = yielded && !restored;
        },
        _document
    );

    bool sawYield = false;
    bool sawRestore = false;
    {
        std::lock_guard lock(handoffMutex);
        sawYield = yielded;
        sawRestore = restored;
    }
    EXPECT_TRUE(ranBeforeRestore) << "yielded=" << sawYield << " restored=" << sawRestore;
    EXPECT_EQ(outcome.result, Gui::GuiPythonGateAdmissionResult::Executed);
}

void ensureQtApplication()
{
    if (QCoreApplication::instance()) {
        return;
    }
    static int argc = 1;
    static char arg0[] = "GuiPythonGateTest";
    static char* argv[] = {arg0, nullptr};
    new QApplication(argc, argv);
}

TEST_F(GuiPythonGateTest, QueuedNonModelCallbacksDrainOnQtLoop)
{
    ensureQtApplication();
    ASSERT_NE(QCoreApplication::instance(), nullptr);

    std::atomic<int> ran {0};
    GilHolderThread holder;
    ASSERT_TRUE(holder.holding());
    for (int i = 0; i < 65; ++i) {
        const auto outcome = Gui::GuiPythonGate::tryAdmit(
            Gui::GuiPythonGateCallbackKind::NonModel,
            [&ran] { ran.fetch_add(1, std::memory_order_relaxed); }
        );
        ASSERT_TRUE(outcome.queued());
    }

    const auto heldUntil = std::chrono::steady_clock::now() + 200ms;
    while (std::chrono::steady_clock::now() < heldUntil) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
    }
    EXPECT_EQ(ran.load(std::memory_order_relaxed), 0);

    holder.release();
    const auto deadline = std::chrono::steady_clock::now() + 3s;
    while (ran.load(std::memory_order_relaxed) < 65 && std::chrono::steady_clock::now() < deadline) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
    }
    EXPECT_EQ(ran.load(std::memory_order_relaxed), 65);
}

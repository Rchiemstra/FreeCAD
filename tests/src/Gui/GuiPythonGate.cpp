// SPDX-License-Identifier: LGPL-2.1-or-later

#include <gtest/gtest.h>

#include <App/Application.h>
#include <App/Document.h>
#include <App/DocumentExecutionLane.h>
#include <App/DocumentWouldBlock.h>
#include <App/MainThreadSignal.h>
#include <App/private/MainThreadSignalTestHooks.h>
#include <Base/Interpreter.h>
#include <Gui/GuiPythonGate.h>
#include <src/App/InitApplication.h>

#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>

#include <QApplication>
#include <QCoreApplication>
#include <QEventLoop>
#include <QPointer>
#include <QScopeGuard>
#include <QTimer>

using namespace std::chrono_literals;

namespace Gui
{
class GuiPythonGateTestAccess
{
public:
    static void setProbeHook(void (*hook)(detail::GilProbePhase), std::chrono::milliseconds timeout = 2ms)
    {
        GuiPythonGate::setProbeHook(hook, timeout);
    }

    static void setCompletionHook(void (*hook)(bool, bool, bool))
    {
        GuiPythonGate::setCompletionHook(hook);
    }

    static void setScheduledPumpHook(void (*hook)(std::size_t))
    {
        GuiPythonGate::setScheduledPumpHook(hook);
    }

    // GIL is released for the wait. onWait runs only while a probe is still in flight.
    static bool waitForProbeIdle(void (*onWait)() = nullptr, std::chrono::milliseconds timeout = 5s)
    {
        return GuiPythonGate::waitForProbeIdle(onWait, timeout);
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
        _previousHooks = App::Test::exchangeMainThreadSignalHooks(
            {&testIsMainThread, &testInvokeOnMain, nullptr}
        );
        // Default createView opens a 3D view. After an observer suite has
        // constructed Gui::Application in this process, that path calls
        // MainWindow::activeWindow on a null main window.
        App::DocumentInitFlags flags;
        flags.createView = false;
        _document = App::GetApplication().newDocument("GuiPythonGate", "GuiPythonGate", flags);
        ASSERT_NE(_document, nullptr);
    }

    void TearDown() override
    {
        App::GetApplication().closeDocument("GuiPythonGate");
        if (_previousHooks) {
            static_cast<void>(App::Test::exchangeMainThreadSignalHooks(*_previousHooks));
            _previousHooks.reset();
        }
    }

    App::Document* _document {nullptr};
    std::optional<App::Test::MainThreadSignalHooks> _previousHooks;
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
            std::unique_lock guard(_mutex);
            _held = true;
            _cv.notify_all();
            _cv.wait(guard, [this] { return _release; });
        })
    {
        std::unique_lock guard(_mutex);
        _cv.wait_for(guard, 10s, [this] { return _held; });
    }

    ~GilHolderThread()
    {
        release();
    }

    GilHolderThread(const GilHolderThread&) = delete;
    GilHolderThread& operator=(const GilHolderThread&) = delete;

    bool holding() const
    {
        std::lock_guard guard(_mutex);
        return _held;
    }

    void release()
    {
        {
            std::lock_guard guard(_mutex);
            _release = true;
            _cv.notify_all();
        }
        if (_thread.joinable()) {
            _thread.join();
        }
    }

private:
    mutable std::mutex _mutex;
    std::condition_variable _cv;
    bool _held {false};
    bool _release {false};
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
    auto ran = std::make_shared<bool>(false);
    GilHolderThread holder;
    ASSERT_TRUE(holder.holding());

    const auto outcome = Gui::GuiPythonGate::tryAdmit(Gui::GuiPythonGateCallbackKind::NonModel, [ran] {
        *ran = true;
    });
    EXPECT_TRUE(outcome.queued());

    holder.release();

    EXPECT_GE(pumpQueuedCallbacksWithinDeadline(), 1U);
    EXPECT_TRUE(*ran);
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

using Gui::detail::GilProbePhase;

void onHandoffProbe(GilProbePhase phase)
{
    std::unique_lock lock(handoffMutex);
    if (phase == GilProbePhase::Requested) {
        // Keep the GUI at request publication until the worker has attempted
        // to restore after the probe dropped the GIL.
        EXPECT_TRUE(handoffCv.wait_for(lock, 5s, [] { return yielded || restored; }));
    }
    else if (phase == GilProbePhase::Released) {
        restoreRequested = true;
        handoffCv.notify_all();
    }
    else if (phase == GilProbePhase::BeforeAcquire && restored) {
        // Let the GUI finish on a regression so the assertions report it.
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
    const auto stop = qScopeGuard([&] {
        Gui::GuiPythonGateTestAccess::setProbeHook(nullptr);
        Base::PyGILStateReleaseTestAccess::setYieldWaitHook(nullptr);
        {
            std::lock_guard lock(handoffMutex);
            releaseWorker = true;
            handoffCv.notify_all();
        }
        worker.join();
    });
    {
        std::unique_lock lock(handoffMutex);
        ASSERT_TRUE(handoffCv.wait_for(lock, 5s, [] { return workerDetached; }));
    }

    Base::PyGILStateReleaseTestAccess::setYieldWaitHook(&onReleaseYieldWait);
    // The worker has dropped the GIL. A probe cancelled by an earlier test can finish.
    ASSERT_TRUE(Gui::GuiPythonGateTestAccess::waitForProbeIdle());
    Gui::GuiPythonGateTestAccess::setProbeHook(&onHandoffProbe, 5s);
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

namespace
{
std::mutex consecutiveProbeMutex;
std::condition_variable consecutiveProbeCv;
int consecutiveRequests = 0;
int consecutiveCompletions = 0;
bool consecutiveProbeReleased = false;
bool snapshotReady = false;
bool snapshotBusy = false;
bool snapshotNewer = false;
bool snapshotCanAdvance = false;

void onCompletionWait(bool busy, bool newer, bool canAdvance)
{
    std::lock_guard lock(consecutiveProbeMutex);
    if (consecutiveRequests == 2 && consecutiveCompletions == 1) {
        snapshotBusy = busy;
        snapshotNewer = newer;
        snapshotCanAdvance = canAdvance;
        snapshotReady = true;
        consecutiveProbeCv.notify_all();
    }
}

void onConsecutiveProbe(GilProbePhase phase)
{
    std::unique_lock lock(consecutiveProbeMutex);
    if (phase == GilProbePhase::Requested) {
        ++consecutiveRequests;
        consecutiveProbeCv.notify_all();
        if (consecutiveRequests == 1) {
            EXPECT_TRUE(consecutiveProbeCv.wait_for(lock, 5s, [] {
                return consecutiveCompletions == 1;
            }));
        }
        else if (consecutiveRequests == 2) {
            EXPECT_TRUE(consecutiveProbeCv.wait_for(lock, 5s, [] { return snapshotReady; }));
            EXPECT_TRUE(snapshotBusy);
            EXPECT_TRUE(snapshotNewer);
            EXPECT_TRUE(snapshotCanAdvance);
        }
    }
    else if (phase == GilProbePhase::Released) {
        consecutiveProbeReleased = true;
    }
    else if (phase == GilProbePhase::Completed && consecutiveProbeReleased) {
        consecutiveProbeReleased = false;
        ++consecutiveCompletions;
        consecutiveProbeCv.notify_all();
        if (consecutiveCompletions == 1) {
            // The helper sees the slot busy with the second request when it
            // resumes handling the first completion.
            EXPECT_TRUE(consecutiveProbeCv.wait_for(lock, 5s, [] {
                return consecutiveRequests == 2;
            }));
        }
    }
}
}  // namespace

TEST_F(GuiPythonGateTest, ConsecutiveProbesRecognizeNewRequest)
{
    {
        std::lock_guard lock(consecutiveProbeMutex);
        consecutiveRequests = 0;
        consecutiveCompletions = 0;
        consecutiveProbeReleased = false;
        snapshotReady = false;
    }
    ASSERT_TRUE(Gui::GuiPythonGateTestAccess::waitForProbeIdle());
    Gui::GuiPythonGateTestAccess::setCompletionHook(&onCompletionWait);
    Gui::GuiPythonGateTestAccess::setProbeHook(&onConsecutiveProbe, 5s);
    const auto resetHook = qScopeGuard([] {
        Gui::GuiPythonGateTestAccess::setProbeHook(nullptr);
        Gui::GuiPythonGateTestAccess::setCompletionHook(nullptr);
    });

    using Result = Gui::GuiPythonGateAdmissionResult;
    int executed = 0;
    const auto admit = [&] {
        const auto outcome = Gui::GuiPythonGate::tryAdmit(
            Gui::GuiPythonGateCallbackKind::ModelTouching,
            [&] { ++executed; },
            _document
        );
        return outcome.result;
    };

    EXPECT_EQ(admit(), Result::Executed);
    EXPECT_EQ(admit(), Result::Executed);
    EXPECT_EQ(executed, 2);

    std::unique_lock lock(consecutiveProbeMutex);
    EXPECT_TRUE(consecutiveProbeCv.wait_for(lock, 5s, [] { return consecutiveCompletions == 2; }));
}

namespace
{
std::mutex timeoutMutex;
std::condition_variable timeoutCv;
int requests = 0;
bool probeReleased = false;
bool allowCompletion = false;
bool probeCompleted = false;
bool completeAtExpiry = false;
GilHolderThread* competingHolder = nullptr;

void onTimeoutProbe(GilProbePhase phase)
{
    std::unique_lock lock(timeoutMutex);
    if (phase == GilProbePhase::Requested) {
        ++requests;
        if (requests == 1) {
            EXPECT_TRUE(timeoutCv.wait_for(lock, 5s, [] { return probeReleased; }));
        }
        else if (requests == 2) {
            // On a regression, let A publish its result while B is waiting.
            allowCompletion = true;
            timeoutCv.notify_all();
        }
    }
    else if (phase == GilProbePhase::Released && !probeReleased) {
        probeReleased = true;
        timeoutCv.notify_all();
        EXPECT_TRUE(timeoutCv.wait_for(lock, 5s, [] { return allowCompletion; }));
    }
    else if (phase == GilProbePhase::Completed && probeReleased) {
        probeCompleted = true;
        timeoutCv.notify_all();
    }
    else if (phase == GilProbePhase::TimedOut && completeAtExpiry) {
        // Publish the late result before the GUI admission returns.
        allowCompletion = true;
        timeoutCv.notify_all();
        EXPECT_TRUE(timeoutCv.wait_for(lock, 5s, [] { return probeCompleted; }));
    }
    else if (phase == GilProbePhase::BeforeAcquire && competingHolder) {
        // A stale success would block the GUI. Release the holder here so
        // the regression reports an erroneous admission instead of hanging.
        competingHolder->release();
    }
}
}  // namespace

TEST_F(GuiPythonGateTest, TimedOutProbeCannotAdmitAnotherRequest)
{
    const auto resetProbe = [](bool completeWhenExpired) {
        std::lock_guard lock(timeoutMutex);
        requests = 0;
        probeReleased = false;
        allowCompletion = false;
        probeCompleted = false;
        completeAtExpiry = completeWhenExpired;
    };
    resetProbe(false);
    ASSERT_TRUE(Gui::GuiPythonGateTestAccess::waitForProbeIdle());
    Gui::GuiPythonGateTestAccess::setProbeHook(&onTimeoutProbe);
    const auto resetHook = qScopeGuard([] {
        Gui::GuiPythonGateTestAccess::setProbeHook(nullptr);
        std::lock_guard lock(timeoutMutex);
        allowCompletion = true;
        timeoutCv.notify_all();
    });
    const auto admit = [this] {
        const auto outcome = Gui::GuiPythonGate::tryAdmit(
            Gui::GuiPythonGateCallbackKind::ModelTouching,
            [] {},
            _document
        );
        return outcome.result;
    };
    using Result = Gui::GuiPythonGateAdmissionResult;

    EXPECT_EQ(admit(), Result::RejectedGilBusy);
    {
        std::unique_lock lock(timeoutMutex);
        ASSERT_TRUE(timeoutCv.wait_for(lock, 5s, [] { return probeReleased; }));
        EXPECT_FALSE(probeCompleted);
    }

    GilHolderThread holder;
    ASSERT_TRUE(holder.holding());
    competingHolder = &holder;
    EXPECT_EQ(admit(), Result::RejectedGilBusy);
    competingHolder = nullptr;
    {
        std::unique_lock lock(timeoutMutex);
        EXPECT_EQ(requests, 1);
        allowCompletion = true;
        timeoutCv.notify_all();
        ASSERT_TRUE(timeoutCv.wait_for(lock, 5s, [] { return probeCompleted; }));
    }
    holder.release();

    resetProbe(true);
    EXPECT_EQ(admit(), Result::RejectedGilBusy);
    {
        std::lock_guard lock(timeoutMutex);
        EXPECT_TRUE(probeCompleted);
    }

    Gui::GuiPythonGateTestAccess::setProbeHook(nullptr, 5s);
    EXPECT_EQ(admit(), Result::Executed);
}

namespace
{
std::mutex settleMutex;
std::condition_variable settleCv;
bool settleHeldAtReleased = false;
bool settleReleaseHelper = false;
bool settleBarrierWaiting = false;
int settleNextRequested = 0;

void onSettleHold(GilProbePhase phase)
{
    if (phase != GilProbePhase::Released) {
        return;
    }
    std::unique_lock lock(settleMutex);
    settleHeldAtReleased = true;
    settleCv.notify_all();
    settleCv.wait(lock, [] { return settleReleaseHelper; });
}

void onSettleBarrierWait()
{
    std::lock_guard lock(settleMutex);
    settleBarrierWaiting = true;
    settleCv.notify_all();
}

void onSettleNext(GilProbePhase phase)
{
    if (phase == GilProbePhase::Requested) {
        std::lock_guard lock(settleMutex);
        ++settleNextRequested;
    }
}
}  // namespace

// A cancelled probe can still be inside Released after the admitting test has
// joined its GIL holder. The next scenario must wait for that cancellation and
// its completion notification, then its first request has to run.
TEST_F(GuiPythonGateTest, CancelledProbeSettlesBeforeNextRequest)
{
    {
        std::lock_guard lock(settleMutex);
        settleHeldAtReleased = false;
        settleReleaseHelper = false;
        settleBarrierWaiting = false;
        settleNextRequested = 0;
    }
    ASSERT_TRUE(Gui::GuiPythonGateTestAccess::waitForProbeIdle());

    Gui::GuiPythonGateTestAccess::setProbeHook(&onSettleHold);
    GilHolderThread holder;
    const auto releaseProbe = qScopeGuard([&] {
        Gui::GuiPythonGateTestAccess::setProbeHook(nullptr);
        std::lock_guard lock(settleMutex);
        settleReleaseHelper = true;
        settleBarrierWaiting = true;
        settleCv.notify_all();
    });
    ASSERT_TRUE(holder.holding());

    using Result = Gui::GuiPythonGateAdmissionResult;
    const auto cancelled = Gui::GuiPythonGate::tryAdmit(
        Gui::GuiPythonGateCallbackKind::ModelTouching,
        [] {},
        _document);
    EXPECT_EQ(cancelled.result, Result::RejectedGilBusy);
    holder.release();
    {
        std::unique_lock lock(settleMutex);
        ASSERT_TRUE(settleCv.wait_for(lock, 5s, [] { return settleHeldAtReleased; }));
    }

    std::thread releaser([] {
        std::unique_lock lock(settleMutex);
        settleCv.wait(lock, [] { return settleBarrierWaiting || settleReleaseHelper; });
        settleReleaseHelper = true;
        settleCv.notify_all();
    });
    const auto joinReleaser = qScopeGuard([&] {
        {
            std::lock_guard lock(settleMutex);
            settleBarrierWaiting = true;
            settleReleaseHelper = true;
            settleCv.notify_all();
        }
        if (releaser.joinable()) {
            releaser.join();
        }
    });

    ASSERT_TRUE(Gui::GuiPythonGateTestAccess::waitForProbeIdle(&onSettleBarrierWait));
    EXPECT_TRUE(settleBarrierWaiting);

    Gui::GuiPythonGateTestAccess::setProbeHook(&onSettleNext, 5s);
    int executed = 0;
    const auto next = Gui::GuiPythonGate::tryAdmit(
        Gui::GuiPythonGateCallbackKind::ModelTouching,
        [&] { ++executed; },
        _document);
    EXPECT_EQ(next.result, Result::Executed);
    EXPECT_EQ(executed, 1);
    {
        std::lock_guard lock(settleMutex);
        EXPECT_EQ(settleNextRequested, 1);
    }
}

namespace
{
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

struct CallbackDrain
{
    int ran = 0;
    QPointer<QEventLoop> loop;
};

QEventLoop* failedPumpLoop = nullptr;
std::vector<std::size_t> scheduledCounts;

void onScheduledPump(std::size_t processed)
{
    if (failedPumpLoop) {
        EXPECT_EQ(processed, 0U);
        failedPumpLoop->exit(1);
    }
    scheduledCounts.push_back(processed);
}
}  // namespace

TEST_F(GuiPythonGateTest, QueuedNonModelCallbacksDrainOnQtLoop)
{
    ensureQtApplication();
    ASSERT_NE(QCoreApplication::instance(), nullptr);

    auto drain = std::make_shared<CallbackDrain>();
    GilHolderThread holder;
    ASSERT_TRUE(holder.holding());
    for (int i = 0; i < 65; ++i) {
        const auto outcome
            = Gui::GuiPythonGate::tryAdmit(Gui::GuiPythonGateCallbackKind::NonModel, [drain] {
                  if (++drain->ran == 65 && drain->loop) {
                      drain->loop->quit();
                  }
              });
        ASSERT_TRUE(outcome.queued());
    }

    scheduledCounts.clear();
    Gui::GuiPythonGateTestAccess::setScheduledPumpHook(&onScheduledPump);
    const auto resetHook = qScopeGuard([] {
        failedPumpLoop = nullptr;
        Gui::GuiPythonGateTestAccess::setScheduledPumpHook(nullptr);
    });
    {
        QEventLoop loop;
        drain->loop = &loop;
        failedPumpLoop = &loop;
        QTimer::singleShot(5s, &loop, &QEventLoop::quit);
        // Force this wait to end while the queue is still full, then destroy
        // its event loop with the callbacks still pending.
        EXPECT_EQ(loop.exec(), 1);
        failedPumpLoop = nullptr;
        EXPECT_EQ(drain->ran, 0);
    }
    EXPECT_TRUE(drain->loop.isNull());
    holder.release();

    Base::PyGILStateLocker gil;
    QEventLoop loop;
    drain->loop = &loop;
    QTimer::singleShot(5s, &loop, &QEventLoop::quit);
    loop.exec();
    EXPECT_EQ(scheduledCounts, (std::vector<std::size_t> {0, 64, 1}));
    EXPECT_EQ(drain->ran, 65);
    drain->loop = nullptr;
    (void)Gui::GuiPythonGate::pumpQueuedCallbacks();
}

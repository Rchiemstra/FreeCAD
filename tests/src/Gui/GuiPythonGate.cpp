// SPDX-License-Identifier: LGPL-2.1-or-later

#include <Python.h>
#include <gtest/gtest.h>

#include <App/CleanupProcess.h>
#include <Gui/Application.h>
#include <Gui/MainWindow.h>

#include <App/Application.h>
#include <App/Document.h>
#include <App/DocumentExecutionLane.h>
#include <App/DocumentWouldBlock.h>
#include <App/MainThreadSignal.h>
#include <App/private/MainThreadSignalTestHooks.h>
#include <Base/Interpreter.h>
#include <Base/Translation.h>
#include <Gui/GuiPythonGate.h>
#include <src/App/InitApplication.h>

#include "MainThreadHooks.h"

#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>

#include <QApplication>
#include <QCoreApplication>
#include <QEventLoop>
#include <QMetaObject>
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

    static void setScheduledPumpHook(void (*hook)(std::size_t))
    {
        GuiPythonGate::setScheduledPumpHook(hook);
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
        _hooks.emplace(&testIsMainThread, &testInvokeOnMain);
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

// A queued callback arms a Qt timer even when the callback is pumped directly.
// Let that timer run so the next test does not see a stale pump scheduled.
void drainScheduledPump()
{
    if (!QCoreApplication::instance()) {
        return;
    }
    QEventLoop loop;
    QTimer::singleShot(20ms, &loop, &QEventLoop::quit);
    loop.exec();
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
    drainScheduledPump();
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
    drainScheduledPump();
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
    }
    Gui::GuiPythonGateTestAccess::setProbeHook(&onConsecutiveProbe);
    const auto resetHook = qScopeGuard([] { Gui::GuiPythonGateTestAccess::setProbeHook(nullptr); });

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

void invokeTranslationOnMain(std::function<void()>&& fn, bool blocking)
{
    EXPECT_TRUE(blocking);
    const bool released = !PyGILState_Check();
    EXPECT_TRUE(released) << "Translation must release the worker GIL before waiting on Qt";
    QMetaObject::invokeMethod(
        QCoreApplication::instance(),
        [fn = std::move(fn), released] {
            // Exercise Python on the GUI thread while the worker waits. Avoid
            // deadlocking on a regression so the assertion can report it.
            std::optional<Base::PyGILStateLocker> gil;
            if (released) {
                gil.emplace();
            }
            fn();
        },
        Qt::BlockingQueuedConnection
    );
}

struct CallbackDrain
{
    int ran = 0;
    QPointer<QEventLoop> loop;
};

QEventLoop* failedPumpLoop = nullptr;
bool sawFullBatch = false;

void onScheduledPump(std::size_t processed)
{
    if (failedPumpLoop) {
        EXPECT_EQ(processed, 0U);
        failedPumpLoop->exit(1);
    }
    sawFullBatch |= processed == 64;
}
}  // namespace

TEST_F(GuiPythonGateTest, WorkerTranslationsReleaseGilWhileWaitingOnQt)
{
    ensureQtApplication();
    ASSERT_NE(Base::Translation::getTranslator(), nullptr);
    // Both the GUI marshal hooks and the Qt queue fallback must work for
    // callers with and without a Python thread state.
    for (const bool useHooks : {true, false}) {
        tests::ScopedMainThreadHooks hooks(
            useHooks ? &testIsMainThread : nullptr,
            useHooks ? &invokeTranslationOnMain : nullptr,
            nullptr
        );
        for (const bool holdGil : {true, false}) {
            SCOPED_TRACE(::testing::Message() << "hooks=" << useHooks << " GIL=" << holdGil);
            QEventLoop loop;
            QTimer::singleShot(5s, &loop, &QEventLoop::quit);
            bool finished = false;
            std::thread worker([&] {
                std::optional<Base::PyGILStateLocker> gil;
                if (holdGil) {
                    gil.emplace();
                }
                EXPECT_EQ(bool(PyGILState_Check()), holdGil);
                EXPECT_FALSE(Base::Translation::installTranslator("missing-gui-gate-test.qm"));
                EXPECT_TRUE(Base::Translation::removeTranslators({"missing-gui-gate-test.qm"}));
                EXPECT_EQ(bool(PyGILState_Check()), holdGil);
                QMetaObject::invokeMethod(&loop, [&] {
                    finished = true;
                    loop.quit();
                }, Qt::QueuedConnection);
            });
            loop.exec();
            EXPECT_TRUE(finished);
            worker.join();
        }
    }
}

TEST_F(GuiPythonGateTest, QueuedNonModelCallbacksDrainOnQtLoop)
{
    ensureQtApplication();
    ASSERT_NE(QCoreApplication::instance(), nullptr);

    // MainWindow::_updateActions() also pumps queued callbacks, in batches of 8.
    // Keep it from consuming part of this test's batch while its event loop runs.
    auto* mainWindow = Gui::MainWindow::getInstance();
    auto* activityTimer = mainWindow
        ? mainWindow->findChild<QTimer*>(QStringLiteral("activityTimer"))
        : nullptr;
    const bool activityWasActive = activityTimer && activityTimer->isActive();
    const int activityInterval = activityTimer ? activityTimer->interval() : 0;
    if (activityTimer) {
        activityTimer->stop();
    }
    const auto restoreActivity = qScopeGuard(
        [activityTimer, activityWasActive, activityInterval] {
            if (activityTimer && activityWasActive) {
                activityTimer->start(activityInterval);
            }
        }
    );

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

    sawFullBatch = false;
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

    QEventLoop loop;
    drain->loop = &loop;
    QTimer::singleShot(5s, &loop, &QEventLoop::quit);
    loop.exec();
    EXPECT_TRUE(sawFullBatch);
    EXPECT_EQ(drain->ran, 65);
}

namespace
{
void slowProbe(GilProbePhase)
{
    std::this_thread::sleep_for(50ms);
}
}  // namespace

TEST_F(GuiPythonGateTest, ObserverPumpRetriesWhenGilProbeFails)
{
    ensureQtApplication();
    Gui::GuiPythonGateTestAccess::setProbeHook(&slowProbe, 1ms);
    const auto resetProbe = qScopeGuard([] { Gui::GuiPythonGateTestAccess::setProbeHook(nullptr); });
    int delivered = 0;
    Gui::GuiPythonGate::setObserverValueEventHandler(
        [&delivered](const Gui::GuiPythonObserverValueEvent&) { ++delivered; });
    const auto resetHandler = qScopeGuard([] { Gui::GuiPythonGate::setObserverValueEventHandler(nullptr); });

    Gui::GuiPythonObserverValueEvent event;
    event.document = *_document->collaborationRevisions().documentIdentity();
    event.observerToken = "observer-gil-failure";
    event.eventKind = "ObjectCreated";
    event.payloadJson = "{\"name\":\"Box\"}";
    Gui::GuiPythonGate::enqueueObserverValueEvent(std::move(event));

    std::optional<Base::PyGILStateRelease> release;
    if (PyGILState_Check()) {
        release.emplace();
    }
    const auto processed = Gui::GuiPythonGate::pumpQueuedCallbacks(64);

    EXPECT_EQ(processed, 0U);
    EXPECT_EQ(delivered, 0);
    Gui::GuiPythonGateTestAccess::setProbeHook(nullptr);
    EXPECT_GE(pumpQueuedCallbacksWithinDeadline(), 1U);
    EXPECT_EQ(delivered, 1);

    // Drain the timer armed by the failed admission so no later test sees a
    // scheduled pump with this test's state.
    QEventLoop loop;
    QTimer::singleShot(50ms, &loop, &QEventLoop::quit);
    loop.exec();
}

TEST(GuiPythonGateNoQtDeathTest, QueuingWithoutQtApplicationIsSafe)
{
    ::testing::FLAGS_gtest_death_test_style = "threadsafe";
    ASSERT_EXIT({
        EXPECT_EQ(QCoreApplication::instance(), nullptr);
        Gui::GuiPythonObserverValueEvent event;
        Gui::GuiPythonGate::enqueueObserverValueEvent(std::move(event));
        std::exit(::testing::Test::HasFailure() ? 1 : 0);
    }, ::testing::ExitedWithCode(0), "");
}

namespace
{
std::mutex shutdownMutex;
std::condition_variable shutdownCv;
bool shutdownParked = false;
bool shutdownRelease = false;
bool shutdownCompleted = false;
int shutdownRequests = 0;

void onShutdownProbe(GilProbePhase phase)
{
    std::unique_lock lock(shutdownMutex);
    if (phase == GilProbePhase::Requested) {
        ++shutdownRequests;
        EXPECT_TRUE(shutdownCv.wait_for(lock, 5s, [] { return shutdownParked; }));
    }
    else if (phase == GilProbePhase::BeforeProbeAcquire) {
        shutdownParked = true;
        shutdownCv.notify_all();
        EXPECT_TRUE(shutdownCv.wait_for(lock, 5s, [] { return shutdownRelease; }));
    }
    else if (phase == GilProbePhase::Completed) {
        shutdownCompleted = true;
    }
}
}

TEST(GuiPythonGateShutdownDeathTest, CleanupJoinsTimedOutProbe)
{
    ::testing::FLAGS_gtest_death_test_style = "threadsafe";
    ASSERT_EXIT({
        tests::initApplication();
        Gui::Application::initApplication();
        static_cast<void>(App::Test::exchangeMainThreadSignalHooks(
            {&testIsMainThread, &testInvokeOnMain, nullptr}));
        EXPECT_EQ(Gui::GuiPythonGate::pumpQueuedCallbacks(0), 0U);
        Gui::GuiPythonGateTestAccess::setProbeHook(&onShutdownProbe);
        const auto admit = [] {
            return Gui::GuiPythonGate::tryAdmit(Gui::GuiPythonGateCallbackKind::ModelTouching, [] {}).result;
        };
        using Result = Gui::GuiPythonGateAdmissionResult;
        EXPECT_EQ(admit(), Result::RejectedGilBusy);
        auto state = PyGILState_Ensure();
        {
            std::lock_guard lock(shutdownMutex);
            shutdownRelease = true;
            shutdownCv.notify_all();
        }
        App::CleanupProcess::callCleanup();
        {
            std::lock_guard lock(shutdownMutex);
            if (!shutdownCompleted) {
                std::fprintf(stderr, "probe did not complete during cleanup\n");
            }
            EXPECT_TRUE(shutdownCompleted);
        }
        EXPECT_TRUE(Py_IsInitialized());
        EXPECT_TRUE(PyGILState_Check());
        PyGILState_Release(state);
        // Cleanup is also safe without the GIL, and repeated shutdown joins
        // nothing. A normal exit records the subprocess's coverage counters.
        Gui::GuiPythonGate::shutdownProbeService();
        EXPECT_EQ(admit(), Result::RejectedGilBusy);
        EXPECT_EQ(shutdownRequests, 1);
        std::exit(::testing::Test::HasFailure() ? 1 : 0);
    }, ::testing::ExitedWithCode(0), "");
}

namespace
{
bool hostShutdownChecked = false;

Gui::GuiPythonGateAdmissionResult admitHostProbe()
{
    auto* state = PyEval_SaveThread();
    const auto outcome
        = Gui::GuiPythonGate::tryAdmit(Gui::GuiPythonGateCallbackKind::ModelTouching, [] {});
    PyEval_RestoreThread(state);
    return outcome.result;
}

PyObject* checkHostProbeShutdown(PyObject*, PyObject*)
{
    {
        std::lock_guard lock(shutdownMutex);
        if (!shutdownCompleted) {
            // Avoid advancing finalization with a live helper on failure.
            std::fprintf(stderr, "probe did not complete during Python atexit\n");
            _Exit(1);
        }
    }
    EXPECT_EQ(admitHostProbe(), Gui::GuiPythonGateAdmissionResult::RejectedGilBusy);
    EXPECT_EQ(shutdownRequests, 1);
    hostShutdownChecked = true;
    Py_RETURN_NONE;
}

PyMethodDef hostShutdownCheck
    = {"checkHostProbeShutdown", &checkHostProbeShutdown, METH_NOARGS, nullptr};
}  // namespace

TEST(GuiPythonGateShutdownDeathTest, HostFinalizationJoinsTimedOutProbe)
{
    ::testing::FLAGS_gtest_death_test_style = "threadsafe";
    ASSERT_EXIT(
        {
            Py_Initialize();
            PyObject* moduleDir = PyUnicode_DecodeFSDefault(FREECAD_TEST_PY_MODULE_DIR);
            if (!moduleDir || PyList_Insert(PySys_GetObject("path"), 0, moduleDir) < 0) {
                PyErr_Print();
                _Exit(1);
            }
            Py_DECREF(moduleDir);

            // Python runs exit callbacks in reverse order of registration.
            PyObject* atexit = PyImport_ImportModule("atexit");
            PyObject* check = PyCFunction_New(&hostShutdownCheck, nullptr);
            PyObject* registered = atexit && check
                ? PyObject_CallMethod(atexit, "register", "O", check)
                : nullptr;
            if (!registered) {
                PyErr_Print();
                _Exit(1);
            }
            Py_DECREF(registered);
            Py_DECREF(check);
            Py_DECREF(atexit);

            PyObject* gui = PyImport_ImportModule("FreeCADGui");
            if (!gui) {
                PyErr_Print();
                _Exit(1);
            }
            Py_DECREF(gui);
            static_cast<void>(App::Test::exchangeMainThreadSignalHooks(
                {&testIsMainThread, &testInvokeOnMain, nullptr}
            ));
            Gui::GuiPythonGateTestAccess::setProbeHook(&onShutdownProbe);
            EXPECT_EQ(admitHostProbe(), Gui::GuiPythonGateAdmissionResult::RejectedGilBusy);
            {
                std::lock_guard lock(shutdownMutex);
                shutdownRelease = true;
                shutdownCv.notify_all();
            }
            EXPECT_EQ(Py_FinalizeEx(), 0);
            EXPECT_TRUE(hostShutdownChecked);
            std::exit(::testing::Test::HasFailure() ? 1 : 0);
        },
        ::testing::ExitedWithCode(0),
        ""
    );
}

TEST(GuiPythonGateShutdownDeathTest, ExitRegistrationCanRetryAfterPythonErrors)
{
    ::testing::FLAGS_gtest_death_test_style = "threadsafe";
    ASSERT_EXIT({
        // A host may call this before initializing Python. Registration must
        // still be possible later, including after a failing Python hook.
        EXPECT_FALSE(Py_IsInitialized());
        Gui::GuiPythonGate::registerProbeShutdownAtExit();
        Py_Initialize();
        EXPECT_EQ(PyRun_SimpleString(
            "import sys\n"
            "sys.modules['atexit'] = None\n"), 0);
        EXPECT_THROW(Gui::GuiPythonGate::registerProbeShutdownAtExit(), Base::PyException);
        PyErr_Clear();
        EXPECT_EQ(PyRun_SimpleString(
            "del sys.modules['atexit']\n"
            "import atexit\n"
            "original_register = atexit.register\n"
            "def failing_register(callback):\n"
            "    raise RuntimeError('registration failure for test')\n"
            "atexit.register = failing_register\n"), 0);
        EXPECT_THROW(Gui::GuiPythonGate::registerProbeShutdownAtExit(), Base::PyException);
        PyErr_Clear();
        EXPECT_EQ(PyRun_SimpleString("atexit.register = original_register\n"), 0);
        EXPECT_NO_THROW(Gui::GuiPythonGate::registerProbeShutdownAtExit());
        EXPECT_NO_THROW(Gui::GuiPythonGate::registerProbeShutdownAtExit());
        EXPECT_EQ(Py_FinalizeEx(), 0);
        Gui::GuiPythonGate::shutdownProbeService();
        std::exit(::testing::Test::HasFailure() ? 1 : 0);
    }, ::testing::ExitedWithCode(0), "");
}

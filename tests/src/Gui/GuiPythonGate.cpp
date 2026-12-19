// SPDX-License-Identifier: LGPL-2.1-or-later

#include <Python.h>
#include <gtest/gtest.h>

#include <QApplication>
#include <QEventLoop>
#include <QPointer>
#include <QThread>
#include <QTimer>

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
#include <src/TimeScale.h>

#include "MainThreadHooks.h"
#include "QtApplicationEnvironment.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <memory>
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

    static PyObject* invokeProbeShutdownAtExit()
    {
        return GuiPythonGate::invokeProbeShutdownAtExitForTest();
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

bool testIsQtGuiThread()
{
    const auto* app = QApplication::instance();
    return app && QThread::currentThread() == app->thread();
}

void ensureGateQtApplication()
{
    if (!QApplication::instance()) {
        static int argc = 1;
        static char name[] = "GuiPythonGate";
        static char* argv[] = {name, nullptr};
        new QApplication(argc, argv);
    }
}

// Drain events queued by earlier tests before this thread holds the GIL across
// an event loop: posted view/provider destruction may need the GIL and would
// otherwise block the GUI thread while the holder thread owns it.
void flushPendingQtEvents()
{
    QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    QCoreApplication::processEvents(QEventLoop::AllEvents);
    QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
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

QPointer<QEventLoop> firstWakeLoop;
std::atomic<bool> firstWakeProbeSeen {false};

void onFirstWakeProbe(Gui::detail::GilProbePhase phase)
{
    if (phase != Gui::detail::GilProbePhase::Requested) {
        return;
    }
    if (firstWakeProbeSeen.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    if (auto* loop = firstWakeLoop.data()) {
        loop->quit();
    }
}

class ScopedFirstWakeProbe
{
public:
    explicit ScopedFirstWakeProbe(QEventLoop& loop)
    {
        firstWakeProbeSeen.store(false, std::memory_order_release);
        firstWakeLoop = &loop;
        Gui::GuiPythonGateTestAccess::setProbeHook(&onFirstWakeProbe);
    }

    ~ScopedFirstWakeProbe()
    {
        Gui::GuiPythonGateTestAccess::setProbeHook(nullptr);
        firstWakeLoop = nullptr;
    }

    ScopedFirstWakeProbe(const ScopedFirstWakeProbe&) = delete;
    ScopedFirstWakeProbe& operator=(const ScopedFirstWakeProbe&) = delete;
};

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

TEST_F(GuiPythonGateTest, NonModelCallbackBurstDrainsAcrossScheduledWakes)
{
    ensureGateQtApplication();

    tests::ScopedMainThreadHooks hooks(&testIsQtGuiThread, &testInvokeOnMain);

    constexpr int callbackCount = 65;
    auto delivered = std::make_shared<std::atomic<int>>(0);
    auto deliveredOnGuiThread = std::make_shared<std::atomic<bool>>(true);
    int accepted = 0;

    QEventLoop loop;
    QPointer<QEventLoop> guardedLoop(&loop);

    std::thread worker([&] {
        for (int index = 0; index < callbackCount; ++index) {
            const auto outcome = Gui::GuiPythonGate::tryAdmit(
                Gui::GuiPythonGateCallbackKind::NonModel,
                [delivered, deliveredOnGuiThread, guardedLoop, callbackCount] {
                    if (QThread::currentThread() != QApplication::instance()->thread()) {
                        deliveredOnGuiThread->store(false, std::memory_order_relaxed);
                    }
                    const int count =
                        delivered->fetch_add(1, std::memory_order_relaxed) + 1;
                    if (count == callbackCount && guardedLoop) {
                        guardedLoop->quit();
                    }
                });
            if (outcome.queued()) {
                ++accepted;
            }
        }
    });
    worker.join();

    ASSERT_EQ(accepted, callbackCount);
    QTimer::singleShot(tests::scaledTimeout(std::chrono::seconds(10)), &loop, &QEventLoop::quit);
    loop.exec();

    EXPECT_EQ(delivered->load(std::memory_order_relaxed), callbackCount);
    EXPECT_TRUE(deliveredOnGuiThread->load(std::memory_order_relaxed));
}

TEST_F(GuiPythonGateTest, NonModelCallbackRetriesWakeAfterGilContention)
{
    ensureGateQtApplication();

    tests::ScopedMainThreadHooks hooks(&testIsQtGuiThread, &testInvokeOnMain);

    flushPendingQtEvents();

    auto delivered = std::make_shared<std::atomic<bool>>(false);
    QEventLoop deliveryLoop;
    QPointer<QEventLoop> guardedDeliveryLoop(&deliveryLoop);

    Gui::GuiPythonGateAdmissionResult admission =
        Gui::GuiPythonGateAdmissionResult::RejectedUnsupported;
    std::thread worker([&] {
        admission = Gui::GuiPythonGate::tryAdmit(
            Gui::GuiPythonGateCallbackKind::NonModel,
            [delivered, guardedDeliveryLoop] {
                delivered->store(true, std::memory_order_relaxed);
                if (guardedDeliveryLoop) {
                    guardedDeliveryLoop->quit();
                }
            }).result;
    });
    worker.join();
    ASSERT_EQ(admission, Gui::GuiPythonGateAdmissionResult::Queued);

    GilHolderThread holder;
    ASSERT_TRUE(holder.holding());

    QEventLoop wakeLoop;
    {
        ScopedFirstWakeProbe probe(wakeLoop);
        QTimer::singleShot(tests::scaledTimeout(std::chrono::seconds(5)), &wakeLoop, &QEventLoop::quit);
        wakeLoop.exec();
        EXPECT_TRUE(firstWakeProbeSeen.load(std::memory_order_acquire));
    }

    holder.release();

    QTimer::singleShot(tests::scaledTimeout(std::chrono::seconds(5)), &deliveryLoop, &QEventLoop::quit);
    deliveryLoop.exec();
    EXPECT_TRUE(delivered->load(std::memory_order_relaxed));
}

TEST_F(GuiPythonGateTest, OnGuiThreadNonModelCallbacksWakeAfterGilContention)
{
    ensureGateQtApplication();

    tests::ScopedMainThreadHooks hooks(&testIsQtGuiThread, &testInvokeOnMain);

    flushPendingQtEvents();

    constexpr int callbackCount = 2;
    auto delivered = std::make_shared<std::atomic<int>>(0);
    auto deliveredOnGuiThread = std::make_shared<std::atomic<bool>>(true);
    QEventLoop deliveryLoop;
    QPointer<QEventLoop> guardedDeliveryLoop(&deliveryLoop);
    auto makeCallback = [&] {
        return [delivered, deliveredOnGuiThread, guardedDeliveryLoop, callbackCount] {
            if (QThread::currentThread() != QApplication::instance()->thread()) {
                deliveredOnGuiThread->store(false, std::memory_order_relaxed);
            }
            if (delivered->fetch_add(1, std::memory_order_relaxed) + 1 == callbackCount
                && guardedDeliveryLoop) {
                guardedDeliveryLoop->quit();
            }
        };
    };

    GilHolderThread holder;
    ASSERT_TRUE(holder.holding());

    {
        App::DocumentExecutionLaneGuiDispatchPumpScope pumpScope;
        ASSERT_FALSE(Gui::GuiPythonGate::gilAvailableForNonBlockingAcquire());
        const auto outcome = Gui::GuiPythonGate::tryAdmit(
            Gui::GuiPythonGateCallbackKind::NonModel,
            makeCallback());
        EXPECT_TRUE(outcome.queued());
    }

    const auto outcome = Gui::GuiPythonGate::tryAdmit(
        Gui::GuiPythonGateCallbackKind::NonModel,
        makeCallback());
    EXPECT_TRUE(outcome.queued());

    QEventLoop wakeLoop;
    {
        ScopedFirstWakeProbe probe(wakeLoop);
        QTimer::singleShot(tests::scaledTimeout(std::chrono::seconds(5)), &wakeLoop, &QEventLoop::quit);
        wakeLoop.exec();
        EXPECT_TRUE(firstWakeProbeSeen.load(std::memory_order_acquire));
    }

    holder.release();

    QTimer::singleShot(tests::scaledTimeout(std::chrono::seconds(5)), &deliveryLoop, &QEventLoop::quit);
    deliveryLoop.exec();

    EXPECT_EQ(delivered->load(std::memory_order_relaxed), callbackCount);
    EXPECT_TRUE(deliveredOnGuiThread->load(std::memory_order_relaxed));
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

TEST_F(GuiPythonGateTest, ObserverEventsRemainQueuedWithoutQtApplication)
{
    constexpr auto marker = "FREECAD_GATE_HEADLESS_QUEUE_CHILD";
    if (qEnvironmentVariableIsEmpty(marker)) {
        ensureGateQtApplication();
        Gui::Test::expectIsolatedGuiTest(
            QStringLiteral("GuiPythonGateTest.ObserverEventsRemainQueuedWithoutQtApplication"),
            QString::fromLatin1(marker));
        return;
    }

    ASSERT_EQ(QCoreApplication::instance(), nullptr);
    Gui::GuiPythonObserverValueEvent event;
    event.document = *_document->collaborationRevisions().documentIdentity();
    event.observerToken = "observer-before-qt";
    event.eventKind = "ObjectCreated";
    event.payloadJson = "{}";
    Gui::GuiPythonGate::enqueueObserverValueEvent(std::move(event));
    EXPECT_GE(pumpQueuedCallbacksWithinDeadline(), 1U);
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

template<typename Predicate>
void requireSignal(
    std::condition_variable& condition,
    std::unique_lock<std::mutex>& lock,
    Predicate predicate,
    const char* what);

template<typename Predicate>
void requireSignalFor(
    std::condition_variable& condition,
    std::unique_lock<std::mutex>& lock,
    Predicate predicate,
    const char* what,
    std::chrono::seconds timeout);

void onProbeShutdown(Gui::detail::GilProbePhase phase)
{
    std::unique_lock lock(probeShutdownMutex);
    switch (phase) {
        case Gui::detail::GilProbePhase::Requested:
            // Start the result timeout only after the helper has parked.
            requireSignal(probeShutdownCv, lock, [] { return probeParked; }, "probe parked");
            break;
        case Gui::detail::GilProbePhase::ProbeBeforeAcquire:
            probeParked = true;
            probeShutdownCv.notify_all();
            // The pass depends on this notification, not on a timeout. The
            // timeout only keeps a regression from hanging the test process.
            requireSignal(probeShutdownCv, lock, [] { return allowProbeEntry; }, "probe entry");
            probeEntered = Py_IsInitialized();
            break;
        case Gui::detail::GilProbePhase::Released:
            probeReleased = true;
            probeShutdownCv.notify_all();
            break;
        case Gui::detail::GilProbePhase::ProbeReady:
        case Gui::detail::GilProbePhase::BeforeAdmit:
        case Gui::detail::GilProbePhase::BeforeAcquire:
        case Gui::detail::GilProbePhase::ShutdownWaitEntered:
        case Gui::detail::GilProbePhase::ShutdownWaitsAdmitted:
            break;
        case Gui::detail::GilProbePhase::ShutdownStarted:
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

template<typename Predicate>
void requireSignal(
    std::condition_variable& condition,
    std::unique_lock<std::mutex>& lock,
    Predicate predicate,
    const char* what)
{
    if (!condition.wait_for(lock, std::chrono::seconds(10), predicate)) {
        std::fprintf(stderr, "timed out waiting for %s\n", what);
        std::_Exit(2);
    }
}

template<typename Predicate>
void requireSignalFor(
    std::condition_variable& condition,
    std::unique_lock<std::mutex>& lock,
    Predicate predicate,
    const char* what,
    std::chrono::seconds timeout)
{
    if (!condition.wait_for(lock, timeout, predicate)) {
        std::fprintf(stderr, "timed out waiting for %s\n", what);
        std::_Exit(2);
    }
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

// Bounds a join that follows an already-observed handshake. The watchdog has
// its own condition variable and exits the process with a diagnostic if the
// join does not complete; it never detaches the worker.
class JoinWatchdog
{
public:
    explicit JoinWatchdog(const char* what)
        : _what(what)
        , _thread([this] {
            std::unique_lock lock(_mutex);
            if (!_cv.wait_for(
                    lock,
                    std::chrono::seconds(10),
                    [this] { return _done.load(std::memory_order_acquire); }
                )) {
                std::fprintf(stderr, "timed out joining %s\n", _what);
                std::_Exit(2);
            }
        })
    {}

    ~JoinWatchdog()
    {
        complete();
    }

    void complete()
    {
        {
            std::lock_guard lock(_mutex);
            _done.store(true, std::memory_order_release);
        }
        _cv.notify_all();
        if (_thread.joinable()) {
            _thread.join();
        }
    }

    JoinWatchdog(const JoinWatchdog&) = delete;
    JoinWatchdog& operator=(const JoinWatchdog&) = delete;

private:
    const char* _what;
    std::mutex _mutex;
    std::condition_variable _cv;
    std::atomic<bool> _done {false};
    std::thread _thread;
};

}  // namespace

TEST(GuiPythonGateShutdownDeathTest, CleanupJoinsParkedProbeWithGilHeld)
{
    ::testing::FLAGS_gtest_death_test_style = "threadsafe";
    ASSERT_EXIT(
        {
            tests::initApplication();
            tests::ScopedMainThreadHooks hooks(&testIsMainThread, &testInvokeOnMain);
            Gui::Application::initApplication();
            resetProbeShutdownState();
            Gui::GuiPythonGateTestAccess::setProbeHook(&onProbeShutdown);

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
            Gui::GuiPythonGateTestAccess::setProbeHook(nullptr);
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
bool lateProbeRequested = false;
bool lateProbeReady = false;
bool probeAtAdmit = false;
bool lateShutdownStarted = false;

void onLateAdmitProbe(Gui::detail::GilProbePhase phase)
{
    std::unique_lock lock(lateAdmitMutex);
    if (phase == Gui::detail::GilProbePhase::Requested) {
        lateProbeRequested = true;
        lateAdmitCv.notify_all();
        // Do not enter the production 2 ms wait until the helper has already
        // published a successful result; the later shutdown is coordinated by
        // BeforeAdmit, not by winning a scheduling race.
        requireSignal(lateAdmitCv, lock, [] { return lateProbeReady; }, "late probe result");
    }
    else if (phase == Gui::detail::GilProbePhase::ProbeReady) {
        lateProbeReady = true;
        lateAdmitCv.notify_all();
    }
    else if (phase == Gui::detail::GilProbePhase::BeforeAdmit) {
        probeAtAdmit = true;
        lateAdmitCv.notify_all();
        requireSignal(lateAdmitCv, lock, [] { return lateShutdownStarted; }, "late shutdown");
    }
    else if (phase == Gui::detail::GilProbePhase::ShutdownStarted) {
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
            Gui::GuiPythonGateTestAccess::setProbeHook(&onLateAdmitProbe);

            std::thread shutdownThread([] {
                std::unique_lock lock(lateAdmitMutex);
                requireSignal(lateAdmitCv, lock, [] { return probeAtAdmit; }, "late admission");
                lock.unlock();
                Gui::GuiPythonGate::shutdownProbeService();
            });
            const auto outcome = Gui::GuiPythonGate::tryAdmit(
                Gui::GuiPythonGateCallbackKind::ModelTouching,
                [] {}
            );
            EXPECT_EQ(outcome.result, Gui::GuiPythonGateAdmissionResult::RejectedGilBusy);
            JoinWatchdog joinWatchdog("late admission shutdown");
            shutdownThread.join();
            joinWatchdog.complete();
            EXPECT_TRUE(lateShutdownStarted);
            Gui::GuiPythonGateTestAccess::setProbeHook(nullptr);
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
bool pendingProbeRequested = false;
bool pendingProbeShutdownStarted = false;

void onPendingProbeShutdown(Gui::detail::GilProbePhase phase)
{
    std::unique_lock lock(pendingProbeMutex);
    if (phase == Gui::detail::GilProbePhase::Requested) {
        pendingProbeRequested = true;
        pendingProbeCv.notify_all();
        // Let shutdown publish _shutdown before this admission enters its wait.
        requireSignal(
            pendingProbeCv,
            lock,
            [] { return pendingProbeShutdownStarted; },
            "pending-probe shutdown"
        );
    }
    else if (phase == Gui::detail::GilProbePhase::ShutdownStarted) {
        pendingProbeShutdownStarted = true;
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
                pendingProbeRequested = false;
                pendingProbeShutdownStarted = false;
            }
            Gui::GuiPythonGateTestAccess::setProbeHook(&onPendingProbeShutdown);

            std::thread shutdownThread([] {
                std::unique_lock lock(pendingProbeMutex);
                requireSignal(
                    pendingProbeCv,
                    lock,
                    [] { return pendingProbeRequested; },
                    "pending probe request"
                );
                lock.unlock();
                Gui::GuiPythonGate::shutdownProbeService();
            });
            const auto outcome = Gui::GuiPythonGate::tryAdmit(
                Gui::GuiPythonGateCallbackKind::ModelTouching,
                [] {}
            );
            EXPECT_EQ(outcome.result, Gui::GuiPythonGateAdmissionResult::RejectedGilBusy);
            JoinWatchdog joinWatchdog("pending-probe shutdown");
            shutdownThread.join();
            joinWatchdog.complete();
            EXPECT_TRUE(pendingProbeShutdownStarted);
            Gui::GuiPythonGateTestAccess::setProbeHook(nullptr);
            std::exit(::testing::Test::HasFailure() ? 1 : 0);
        },
        ::testing::ExitedWithCode(0),
        ""
    );
}

namespace
{
std::mutex concurrentShutdownMutex;
std::condition_variable concurrentShutdownCv;
bool concurrentHelperParked = false;
bool concurrentHelperRelease = false;
bool concurrentShutdownStarted = false;
bool concurrentWaitEntered = false;

void onConcurrentShutdown(Gui::detail::GilProbePhase phase)
{
    std::unique_lock lock(concurrentShutdownMutex);
    if (phase == Gui::detail::GilProbePhase::Requested) {
        // Start the result timeout only after the helper has parked.
        requireSignal(
            concurrentShutdownCv,
            lock,
            [] { return concurrentHelperParked; },
            "concurrent helper parked"
        );
    }
    else if (phase == Gui::detail::GilProbePhase::ProbeBeforeAcquire) {
        concurrentHelperParked = true;
        concurrentShutdownCv.notify_all();
        // Longer than the orchestration wait so a missing barrier produces a
        // clean assertion failure rather than a helper-release timeout.
        if (!concurrentShutdownCv.wait_for(
                lock,
                std::chrono::seconds(30),
                [] { return concurrentHelperRelease; }
            )) {
            std::fputs("timed out waiting for concurrent helper release\n", stderr);
            std::_Exit(2);
        }
    }
    else if (phase == Gui::detail::GilProbePhase::ShutdownStarted) {
        concurrentShutdownStarted = true;
        concurrentShutdownCv.notify_all();
    }
    else if (phase == Gui::detail::GilProbePhase::ShutdownWaitEntered) {
        concurrentWaitEntered = true;
        concurrentShutdownCv.notify_all();
    }
}

template<typename Predicate>
bool waitForConcurrentShutdown(Predicate predicate)
{
    std::unique_lock lock(concurrentShutdownMutex);
    return concurrentShutdownCv.wait_for(lock, std::chrono::seconds(10), predicate);
}
}  // namespace

TEST(GuiPythonGateShutdownDeathTest, ConcurrentShutdownWaitsForHelperJoin)
{
    ::testing::FLAGS_gtest_death_test_style = "threadsafe";
    ASSERT_EXIT(
        {
            tests::initApplication();
            tests::ScopedMainThreadHooks hooks(&testIsMainThread, &testInvokeOnMain);
            Gui::Application::initApplication();
            {
                std::lock_guard lock(concurrentShutdownMutex);
                concurrentHelperParked = false;
                concurrentHelperRelease = false;
                concurrentShutdownStarted = false;
                concurrentWaitEntered = false;
            }
            Gui::GuiPythonGateTestAccess::setProbeHook(&onConcurrentShutdown);

            const auto timedOut = Gui::GuiPythonGate::tryAdmit(
                Gui::GuiPythonGateCallbackKind::ModelTouching,
                [] {}
            );
            EXPECT_EQ(timedOut.result, Gui::GuiPythonGateAdmissionResult::RejectedGilBusy);
            EXPECT_TRUE(waitForConcurrentShutdown([] { return concurrentHelperParked; }));

            std::atomic<bool> firstDone {false};
            std::atomic<bool> secondDone {false};
            std::thread first([&firstDone] {
                Gui::GuiPythonGate::shutdownProbeService();
                firstDone.store(true, std::memory_order_release);
            });
            EXPECT_TRUE(waitForConcurrentShutdown([] { return concurrentShutdownStarted; }));

            std::thread second([&secondDone] {
                Gui::GuiPythonGate::shutdownProbeService();
                secondDone.store(true, std::memory_order_release);
            });
            const bool sawWait = waitForConcurrentShutdown([] { return concurrentWaitEntered; });
            EXPECT_TRUE(sawWait);
            EXPECT_FALSE(secondDone.load(std::memory_order_acquire));

            {
                std::lock_guard lock(concurrentShutdownMutex);
                concurrentHelperRelease = true;
                concurrentShutdownCv.notify_all();
            }
            JoinWatchdog joinWatchdog("concurrent shutdown");
            first.join();
            second.join();
            joinWatchdog.complete();
            EXPECT_TRUE(firstDone.load(std::memory_order_acquire));
            EXPECT_TRUE(secondDone.load(std::memory_order_acquire));
            if (::testing::Test::HasFailure()) {
                std::fprintf(
                    stderr,
                    "concurrent shutdown: started=%d waitEntered=%d firstDone=%d secondDone=%d\n",
                    concurrentShutdownStarted,
                    concurrentWaitEntered,
                    firstDone.load(std::memory_order_acquire),
                    secondDone.load(std::memory_order_acquire)
                );
            }
            Gui::GuiPythonGateTestAccess::setProbeHook(nullptr);
            std::exit(::testing::Test::HasFailure() ? 1 : 0);
        },
        ::testing::ExitedWithCode(0),
        ""
    );
}

namespace
{
std::mutex admittedMutex;
std::condition_variable admittedCv;
bool admittedProbeRequested = false;
bool admittedProbeReady = false;
bool admittedPaused = false;
bool releaseAdmitted = false;
bool shutdownWaitsAdmitted = false;
std::atomic<bool> admittedShutdownDone {false};
std::atomic<bool> admittedDriverSawWait {false};
std::atomic<bool> admittedShutdownDoneBeforeRelease {false};

void onBeforeEnsureProbe(Gui::detail::GilProbePhase phase)
{
    std::unique_lock lock(admittedMutex);
    if (phase == Gui::detail::GilProbePhase::Requested) {
        admittedProbeRequested = true;
        admittedCv.notify_all();
        // Do not enter the production 2 ms wait until the helper has already
        // published a successful result. This mirrors onLateAdmitProbe and
        // keeps the test on the shutdown barrier rather than a scheduling
        // race.
        requireSignal(
            admittedCv,
            lock,
            [] { return admittedProbeReady; },
            "admitted probe result"
        );
    }
    else if (phase == Gui::detail::GilProbePhase::ProbeReady) {
        admittedProbeReady = true;
        admittedCv.notify_all();
    }
    else if (phase == Gui::detail::GilProbePhase::BeforeAcquire) {
        admittedPaused = true;
        admittedCv.notify_all();
        // Longer than the driver's observation window so old code fails on
        // its assertions rather than on this release timeout.
        requireSignalFor(
            admittedCv,
            lock,
            [] { return releaseAdmitted; },
            "admitted caller release",
            std::chrono::seconds(30)
        );
    }
    else if (phase == Gui::detail::GilProbePhase::ShutdownWaitsAdmitted) {
        shutdownWaitsAdmitted = true;
        admittedCv.notify_all();
    }
}
}  // namespace

TEST(GuiPythonGateShutdownDeathTest, ShutdownWaitsForAdmittedCallerBeforeEnsure)
{
    ::testing::FLAGS_gtest_death_test_style = "threadsafe";
    ASSERT_EXIT(
        {
            tests::initApplication();
            tests::ScopedMainThreadHooks hooks(&testIsMainThread, &testInvokeOnMain);
            Gui::Application::initApplication();
            {
                std::lock_guard lock(admittedMutex);
                admittedProbeRequested = false;
                admittedProbeReady = false;
                admittedPaused = false;
                releaseAdmitted = false;
                shutdownWaitsAdmitted = false;
            }
            admittedShutdownDone.store(false);
            admittedDriverSawWait.store(false);
            admittedShutdownDoneBeforeRelease.store(false);
            Gui::GuiPythonGateTestAccess::setProbeHook(&onBeforeEnsureProbe);

            std::thread driver([] {
                {
                    std::unique_lock lock(admittedMutex);
                    requireSignal(
                        admittedCv,
                        lock,
                        [] { return admittedProbeRequested; },
                        "admitted probe request"
                    );
                    requireSignal(
                        admittedCv,
                        lock,
                        [] { return admittedProbeReady; },
                        "admitted probe result"
                    );
                    requireSignal(
                        admittedCv,
                        lock,
                        [] { return admittedPaused; },
                        "admitted caller pause"
                    );
                }
                std::thread shutdownThread([] {
                    Gui::GuiPythonGate::shutdownProbeService();
                    admittedShutdownDone.store(true, std::memory_order_release);
                });
                bool sawWait = false;
                {
                    std::unique_lock lock(admittedMutex);
                    sawWait = admittedCv.wait_for(
                        lock,
                        std::chrono::seconds(10),
                        [] { return shutdownWaitsAdmitted; }
                    );
                }
                admittedDriverSawWait.store(sawWait, std::memory_order_release);
                bool doneBeforeRelease = false;
                {
                    std::lock_guard lock(admittedMutex);
                    doneBeforeRelease = admittedShutdownDone.load(std::memory_order_acquire);
                    releaseAdmitted = true;
                }
                admittedCv.notify_all();
                JoinWatchdog joinWatchdog("admitted-caller shutdown");
                shutdownThread.join();
                joinWatchdog.complete();
                admittedShutdownDoneBeforeRelease.store(
                    doneBeforeRelease,
                    std::memory_order_release
                );
            });

            const auto outcome = Gui::GuiPythonGate::tryAdmit(
                Gui::GuiPythonGateCallbackKind::ModelTouching,
                [] {}
            );
            EXPECT_EQ(outcome.result, Gui::GuiPythonGateAdmissionResult::Executed);
            driver.join();
            bool sawProbeRequested = false;
            bool sawProbeReady = false;
            {
                std::lock_guard lock(admittedMutex);
                sawProbeRequested = admittedProbeRequested;
                sawProbeReady = admittedProbeReady;
            }
            EXPECT_TRUE(sawProbeRequested);
            EXPECT_TRUE(sawProbeReady);
            EXPECT_TRUE(admittedDriverSawWait.load(std::memory_order_acquire));
            EXPECT_FALSE(admittedShutdownDoneBeforeRelease.load(std::memory_order_acquire));
            EXPECT_TRUE(admittedShutdownDone.load(std::memory_order_acquire));
            if (::testing::Test::HasFailure()) {
                std::fprintf(
                    stderr,
                    "admitted shutdown: sawWait=%d doneBeforeRelease=%d done=%d\n",
                    admittedDriverSawWait.load(std::memory_order_acquire),
                    admittedShutdownDoneBeforeRelease.load(std::memory_order_acquire),
                    admittedShutdownDone.load(std::memory_order_acquire)
                );
            }
            Gui::GuiPythonGateTestAccess::setProbeHook(nullptr);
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
            Gui::GuiPythonGateTestAccess::setProbeHook(&onProbeShutdown);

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
                // Never re-enter a finalized interpreter just to clean up
                // after an already-failed assertion; the failure is recorded.
                std::_Exit(1);
            }
            Gui::GuiPythonGate::shutdownProbeService();
            Gui::GuiPythonGate::registerProbeShutdownAtExit();
            std::exit(::testing::Test::HasFailure() ? 1 : 0);
        },
        ::testing::ExitedWithCode(0),
        ""
    );
}

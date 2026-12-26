// SPDX-License-Identifier: LGPL-2.1-or-later

#include <gtest/gtest.h>

#include <App/Application.h>
#include <App/CollaborativeOperation.h>
#include <App/Document.h>
#include <App/DocumentCollaborationService.h>
#include <App/DocumentCommandHandle.h>
#include <App/DocumentExecutionLane.h>
#include <App/DocumentLifetimeSnapshot.h>
#include <App/DocumentRecomputeCoordinator.h>
#include <App/DocumentExecutionStall.h>
#include <App/DocumentFileWriter.h>
#include <App/DocumentHandle.h>
#include <App/DocumentPythonCommand.h>
#include <App/DocumentWouldBlock.h>
#include <App/DocumentExecutionTelemetry.h>
#include <App/FeatureTest.h>
#include <App/MainThreadSignal.h>
#include <App/MutationClassification.h>
#include <App/PropertyLinks.h>
#include <App/PropertyStandard.h>
#include <App/RecomputeHandle.h>
#include <App/RecoverySnapshot.h>
#include <App/RecomputeHandlePy.h>
#include <App/private/CollaborativeOperationRegistryInternal.h>
#include <App/private/DocumentCommandReceipt.h>
#include <Base/Console.h>
#include <Base/Interpreter.h>
#include <Base/Tools.h>
#include <src/App/InitApplication.h>
#include <src/TimeScale.h>

#include <array>
#include <atomic>
#include <array>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <algorithm>
#include <deque>
#include <future>
#include <optional>
#include <map>
#include <memory>
#include <mutex>
#include <sstream>
#include <stdexcept>
#include <stop_token>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

using namespace std::chrono_literals;

namespace App::Internal
{

class DocumentExecutionLaneTestAccess
{
public:
    using Hook = void (*)();

    static bool tryAcquireWriterExclusion(Document& document)
    {
        Document::WriterExclusionScope scope(document);
        return scope.acquired();
    }

    static void withWriterSpan(Document& document, const std::function<void()>& operation)
    {
        Document::WriterSpanScope scope(document);
        operation();
    }

    static bool readinessReadyOnOwnerWhileWriterExclusionHeld(Document& document)
    {
        Document::WriterExclusionScope scope(document);
        return scope.acquired() && document.getMutationReadiness().ready;
    }

    static DocumentMutationReadiness readinessWhileWriterExclusionHeld(Document& document)
    {
        Document::WriterExclusionScope scope(document);
        if (!scope.acquired()) {
            return {};
        }
        DocumentMutationReadiness foreign;
        std::thread query([&] { foreign = document.getMutationReadiness(); });
        query.join();
        return foreign;
    }

    static DocumentCommandRecomputeObservation observe(
        const DocumentExecutionLane& lane, const DocumentRecomputeSnapshot& snapshot)
    {
        return lane.makeRecomputeObservation(snapshot);
    }

    static DocumentRecomputeSnapshot restore(
        const DocumentExecutionLane& lane, const DocumentCommandRecomputeObservation& observation)
    {
        return lane.recomputeSnapshotFromObservation(observation);
    }

    static bool isCollaborationOwnerThread(const Document& document) noexcept
    {
        return document.isCollaborationOwnerThread();
    }

    [[nodiscard]] static bool tryLockMutex(const DocumentExecutionLane& lane)
    {
        std::unique_lock<std::mutex> probe(lane._mutex, std::try_to_lock);
        return probe.owns_lock();
    }

    [[nodiscard]] static std::unique_lock<std::mutex> lockMutex(
        const DocumentExecutionLane& lane)
    {
        return std::unique_lock<std::mutex>(lane._mutex);
    }

    static void setPrePumpSnapshotCaptureHook(Hook hook) noexcept
    {
        DocumentExecutionLane::_prePumpSnapshotCaptureTestHook.store(
            hook, std::memory_order_release);
    }

    static void setPumpSnapshotCaptureHook(Hook hook) noexcept
    {
        DocumentExecutionLane::_pumpSnapshotCaptureTestHook.store(
            hook, std::memory_order_release);
    }

    static void setPrePublishActiveSnapshotHook(Hook hook) noexcept
    {
        DocumentExecutionLane::_prePublishActiveSnapshotTestHook.store(
            hook, std::memory_order_release);
    }

    static void setPreCancelSnapshotMutationHook(Hook hook) noexcept
    {
        DocumentExecutionLane::_preCancelSnapshotMutationTestHook.store(
            hook, std::memory_order_release);
    }

    static void setTerminalSnapshotVisibleHook(Hook hook) noexcept
    {
        DocumentExecutionLane::_terminalSnapshotVisibleTestHook.store(
            hook, std::memory_order_release);
    }

    using LaneHook = void (*)(const DocumentExecutionLane*);

    static void setDestructorEntryHook(LaneHook hook) noexcept
    {
        DocumentExecutionLane::_destructorEntryTestHook.store(
            hook, std::memory_order_release);
    }

    static void setCloseWaiterNotifyHook(LaneHook hook) noexcept
    {
        closeWaiterNotifyTestHook.store(hook, std::memory_order_release);
    }

    static void setCloseRetryWaitHook(Hook hook) noexcept
    {
        DocumentExecutionLane::_closeRetryWaitTestHook.store(
            hook, std::memory_order_release);
    }

    static bool stableNotificationActive(const Document& document) noexcept
    {
        return document.collaborationStableNotificationActive();
    }

    static void emitStableNotification(const Document& document)
    {
        document.emitCollaborationBecameStable();
    }
};

}  // namespace App::Internal

namespace
{

std::atomic<const App::DocumentExecutionLane*> expectedDestructorLane {nullptr};
std::atomic<std::promise<void>*> destructorEnteredSignal {nullptr};
std::atomic<const App::DocumentExecutionLane*> expectedNotifyLane {nullptr};
std::atomic<std::promise<void>*> closeWaiterNotifySignal {nullptr};
std::atomic<std::promise<void>*> closeRetryWaitSignal {nullptr};

void signalLaneDestructor(const App::DocumentExecutionLane* lane)
{
    if (lane != expectedDestructorLane.load(std::memory_order_acquire)) {
        return;
    }
    if (auto* signal = destructorEnteredSignal.exchange(nullptr, std::memory_order_acq_rel)) {
        signal->set_value();
    }
}

void signalCloseWaiterNotify(const App::DocumentExecutionLane* lane)
{
    if (lane != expectedNotifyLane.load(std::memory_order_acquire)) {
        return;
    }
    if (auto* signal = closeWaiterNotifySignal.exchange(nullptr, std::memory_order_acq_rel)) {
        signal->set_value();
    }
}

void signalCloseRetryWait()
{
    if (auto* signal = closeRetryWaitSignal.exchange(nullptr, std::memory_order_acq_rel)) {
        signal->set_value();
    }
}

constexpr std::string_view LaneBlockingRecomputeOperationType =
    "FreeCAD.Tests.DocumentExecutionLaneBlockingRecompute";

class LaneBlockingRecomputeState
{
public:
    bool block(const std::stop_token stopToken)
    {
        static_cast<void>(stopToken);
        {
            std::lock_guard lock(_mutex);
            _started = true;
        }
        _changed.notify_all();
        const auto result = App::DocumentExecutionStall::run(_stopSource.get_token(), 30s);
        return !result.completed;
    }

    bool waitUntilStarted(const std::chrono::milliseconds timeout = 5s)
    {
        std::unique_lock lock(_mutex);
        return _changed.wait_for(lock, timeout, [&] { return _started; });
    }

    void release()
    {
        _stopSource.request_stop();
    }

    void reset()
    {
        _stopSource = std::stop_source {};
        std::lock_guard lock(_mutex);
        _started = false;
    }

private:
    std::mutex _mutex;
    std::condition_variable _changed;
    std::stop_source _stopSource;
    bool _started {false};
};

class LaneBlockingRecomputeStore
{
public:
    static void add(const std::string& token,
                    const std::shared_ptr<LaneBlockingRecomputeState>& state)
    {
        std::lock_guard lock(Mutex);
        States[token] = state;
    }

    static void remove(const std::string& token)
    {
        std::lock_guard lock(Mutex);
        States.erase(token);
    }

    static std::shared_ptr<LaneBlockingRecomputeState> get(const std::string& token)
    {
        std::lock_guard lock(Mutex);
        const auto found = States.find(token);
        return found == States.end() ? nullptr : found->second.lock();
    }

private:
    static inline std::mutex Mutex;
    static inline std::map<std::string, std::weak_ptr<LaneBlockingRecomputeState>> States;
};

class LaneBlockingRecomputeOperation final: public App::CollaborativeOperation
{
public:
    std::string_view typeId() const noexcept override
    {
        return LaneBlockingRecomputeOperationType;
    }

    void apply(App::Document&) const override
    {}

    App::CollaborativePostconditionResult checkPostcondition(
        const App::Document&) const override
    {
        return {true, {}};
    }
};

void ensureLaneBlockingRecomputeAdapterRegistered()
{
    static std::once_flag registered;
    std::call_once(registered, [] {
        static_cast<void>(App::Internal::CollaborativeOperationRegistrar::registerAdapter(
            std::string(LaneBlockingRecomputeOperationType),
            [](const App::Document&,
               const App::CollaborativeOperationIntent& intent) {
                if (intent.arguments.size() != 1 || !intent.arguments.contains("token")) {
                    throw std::invalid_argument("invalid lane blocking recompute intent");
                }
                auto state = LaneBlockingRecomputeStore::get(intent.arguments.at("token"));
                if (!state) {
                    throw std::invalid_argument("unknown lane blocking recompute state");
                }
                App::CollaborativeOperationPreparation::DetachedTask task =
                    [state = std::move(state)](const std::stop_token stopToken) {
                        if (!state->block(stopToken)) {
                            throw std::runtime_error("lane blocking recompute was cancelled");
                        }
                        return std::make_unique<const LaneBlockingRecomputeOperation>();
                    };
                return App::CollaborativeOperationPreparation {
                    {},
                    {},
                    {},
                    std::move(task),
                    App::PreparationPolicy::DetachedInProcess};
            }));
    });
}

void waitForApplicationClosePermitted(App::DocumentExecutionLane* lane,
                                      const std::chrono::milliseconds timeout = 5s)
{
    if (!lane) {
        return;
    }
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (!lane->permitsApplicationClose()
           && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(5ms);
    }
}

void closeDocumentAllowingLaneWait(const char* docName)
{
    auto* document = App::GetApplication().getDocument(docName);
    if (!document) {
        return;
    }
    if (auto* lane = document->executionLane()) {
        waitForApplicationClosePermitted(lane);
        ASSERT_TRUE(lane->permitsApplicationClose())
            << "application close still blocked by lane command or admission";
    }

    const auto close = [&] {
        return App::GetApplication().closeDocument(docName);
    };
    if (App::DocumentWouldBlock::isGuiThread()) {
        std::jthread worker([&] {
            ASSERT_TRUE(close()) << "closeDocument failed after lane became idle";
        });
        worker.join();
    }
    else {
        ASSERT_TRUE(close()) << "closeDocument failed after lane became idle";
    }
}

class GuiCloseDispatcher
{
public:
    explicit GuiCloseDispatcher(bool serviceWaits = false)
        : _state(std::make_shared<State>())
        , _serviceWaits(serviceWaits)
    {
        {
            std::lock_guard lock(ActiveMutex);
            Active = _state;
        }
        App::MainThreadSignalConfig::setHooks(&isMain, &invoke);
        if (_serviceWaits) {
            App::MainThreadSignalConfig::setServiceHook(&service);
        }
    }

    ~GuiCloseDispatcher()
    {
        if (_serviceWaits) {
            App::MainThreadSignalConfig::setServiceHook(nullptr);
        }
        App::MainThreadSignalConfig::setHooks(nullptr, nullptr);
        {
            std::lock_guard lock(ActiveMutex);
            if (Active == _state) {
                Active.reset();
            }
        }
        std::deque<std::shared_ptr<Task>> pending;
        {
            std::lock_guard lock(_state->mutex);
            _state->stopped = true;
            pending.swap(_state->tasks);
        }
        _state->changed.notify_all();
        for (const auto& task : pending) {
            task->finish();
        }
    }

    GuiCloseDispatcher(const GuiCloseDispatcher&) = delete;
    GuiCloseDispatcher& operator=(const GuiCloseDispatcher&) = delete;

    bool runOne(const std::chrono::milliseconds timeout)
    {
        return runOne(_state, timeout);
    }

private:
    struct Task
    {
        std::function<void()> callback;
        std::mutex mutex;
        std::condition_variable changed;
        bool done {false};
        bool blocking {false};

        void finish()
        {
            {
                std::lock_guard lock(mutex);
                done = true;
            }
            changed.notify_all();
        }
    };

    struct State
    {
        const std::thread::id main {std::this_thread::get_id()};
        std::mutex mutex;
        std::condition_variable changed;
        std::deque<std::shared_ptr<Task>> tasks;
        bool stopped {false};
    };

    static std::shared_ptr<State> activeState()
    {
        std::lock_guard lock(ActiveMutex);
        return Active;
    }

    static bool isMain()
    {
        const auto state = activeState();
        return state && std::this_thread::get_id() == state->main;
    }

    static void invoke(std::function<void()>&& callback, const bool blocking)
    {
        const auto state = activeState();
        if (!state || std::this_thread::get_id() == state->main) {
            callback();
            return;
        }
        auto task = std::make_shared<Task>();
        task->callback = std::move(callback);
        task->blocking = blocking;
        {
            std::lock_guard lock(state->mutex);
            if (state->stopped) {
                return;
            }
            state->tasks.push_back(task);
        }
        state->changed.notify_one();
        if (!blocking) {
            return;
        }
        std::unique_lock lock(task->mutex);
        task->changed.wait(lock, [&] { return task->done; });
    }

    static void service(const std::chrono::milliseconds timeout)
    {
        if (const auto state = activeState()) {
            static_cast<void>(runOne(state, timeout));
        }
    }

    static bool runOne(const std::shared_ptr<State>& state, const std::chrono::milliseconds timeout)
    {
        std::shared_ptr<Task> task;
        {
            std::unique_lock lock(state->mutex);
            if (!state->changed
                     .wait_for(lock, timeout, [&] { return state->stopped || !state->tasks.empty(); })
                || state->stopped) {
                return false;
            }
            task = std::move(state->tasks.front());
            state->tasks.pop_front();
        }
        struct Completion
        {
            std::shared_ptr<Task> task;
            ~Completion()
            {
                task->finish();
            }
        } completion {task};
        std::optional<App::MainThreadSignalConfig::BlockingInvokeScope> scope;
        if (task->blocking) {
            scope.emplace();
        }
        task->callback();
        return true;
    }

    static inline std::mutex ActiveMutex;
    static inline std::shared_ptr<State> Active;
    const std::shared_ptr<State> _state;
    const bool _serviceWaits;
};

class DocumentExecutionLaneTest : public ::testing::Test
{
protected:
    static void SetUpTestSuite()
    {
        tests::initApplication();
        ensureLaneBlockingRecomputeAdapterRegistered();
    }

    void SetUp() override
    {
        _docName = App::GetApplication().getUniqueDocumentName("lane-test");
        _doc = App::GetApplication().newDocument(_docName.c_str(), "testUser");
        _blockingToken = _docName + "-lane-stall";
        _blocking = std::make_shared<LaneBlockingRecomputeState>();
        LaneBlockingRecomputeStore::add(_blockingToken, _blocking);
    }

    void TearDown() override
    {
        if (_blocking) {
            _blocking->release();
        }
        LaneBlockingRecomputeStore::remove(_blockingToken);
        closeDocumentAllowingLaneWait(_docName.c_str());
        _doc = nullptr;
    }

    App::Document* doc() const noexcept
    {
        return _doc;
    }

    App::DocumentCommand makeRecomputeCommand(const std::string& coalescingKey,
                                              int options = 0) const
    {
        App::DocumentCommand command;
        command.kind = App::DocumentCommandKind::Recompute;
        command.document = doc()->executionHandle().identity();
        command.recompute = App::DocumentCommandRecomputePayload {};
        command.recompute->coalescingKey = coalescingKey;
        command.recompute->options = options;
        return command;
    }

    App::DocumentCommand makeLaneBlockingRecomputeCommand(int options = 0) const
    {
        return makeRecomputeCommand(std::string("lane-stall:") + _blockingToken, options);
    }

    struct RunningRecompute
    {
        App::DocumentCommandHandle command;
        App::DocumentRecomputeId id;
    };

    RunningRecompute startBlockedRecompute()
    {
        _blocking->reset();
        auto execution = doc()->executionHandle();
        const auto outcome = execution.trySubmit(makeLaneBlockingRecomputeCommand());
        if (outcome.result != App::DocumentCommandSubmitResult::Accepted) {
            throw std::runtime_error("blocking lane recompute was not accepted: " + outcome.diagnostic);
        }
        if (!_blocking->waitUntilStarted(tests::scaledTimeout(5s))) {
            throw std::runtime_error("blocking lane recompute did not start");
        }
        App::DocumentCommandHandle command(outcome.commandId, execution.identity());
        // Observe after the owner has submitted the reserved ID to the coordinator.
        auto observed = doc()->executionLane()->postToOwner([command] { return command.status(); });
        if (observed.wait_for(tests::scaledTimeout(5s)) != std::future_status::ready) {
            throw std::runtime_error("owner did not publish the blocking recompute");
        }
        const auto snapshot = observed.get();
        if (!snapshot.recompute || snapshot.recompute->id == 0) {
            throw std::runtime_error("blocking lane recompute has no admission id");
        }
        return {command, static_cast<App::DocumentRecomputeId>(snapshot.recompute->id)};
    }

    App::DocumentCommand makeKindCommand(App::DocumentCommandKind kind) const
    {
        App::DocumentCommand command;
        command.kind = kind;
        command.document = doc()->executionHandle().identity();
        return command;
    }

    static bool waitForTerminal(App::DocumentCommandHandle& commandHandle,
                                const std::chrono::milliseconds timeout = 5s)
    {
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        App::DocumentCommandSnapshot snapshot;
        do {
            snapshot = commandHandle.status();
            if (snapshot.terminal()) {
                return true;
            }
            std::this_thread::sleep_for(5ms);
        } while (std::chrono::steady_clock::now() < deadline);
        return snapshot.terminal();
    }

    void expectDeferredClose(App::Document* closing, bool fenced);

    void verifyPreSubmitShutdown(const std::string& reason)
    {
        auto* lane = doc()->executionLane();
        ASSERT_NE(lane, nullptr);
        auto command = lane->dispatchToOwner([&] {
            auto execution = doc()->executionHandle();
            const auto outcome = execution.trySubmit(makeRecomputeCommand("shutdown-before-submit"));
            if (!outcome.accepted()) {
                throw std::runtime_error(outcome.diagnostic);
            }
            App::DocumentCommandHandle handle(outcome.commandId, execution.identity());
            lane->requestShutdown(reason);
            return handle;
        });
        ASSERT_TRUE(waitForTerminal(command));
        lane->joinThread();
        const auto snapshot = command.status();
        EXPECT_EQ(snapshot.state, App::DocumentCommandState::Cancelled);
        EXPECT_EQ(snapshot.diagnostic, reason.empty() ? "document closing" : reason);
        ASSERT_TRUE(snapshot.recompute);
        EXPECT_FALSE(doc()->recomputeCoordinator().status(snapshot.recompute->id));
    }

    std::string _docName;
    std::string _blockingToken;
    App::Document* _doc {};
    std::shared_ptr<LaneBlockingRecomputeState> _blocking;
};

TEST_F(DocumentExecutionLaneTest, ShutdownBeforeRecomputeSubmissionKeepsCallerReason)
{
    verifyPreSubmitShutdown("native pre-submit shutdown");
}

TEST_F(DocumentExecutionLaneTest, ShutdownBeforeRecomputeSubmissionUsesDefaultReason)
{
    verifyPreSubmitShutdown("");
}

TEST_F(DocumentExecutionLaneTest, ResultTransferExceptionReachesFutureAndLaneContinues)
{
    // libstdc++ move-constructs the promise value. MSVC default-constructs it
    // and move-assigns. Both transfers throw on the second move. The instance
    // with moves == 1 is the one held in the lane optional; only its destructor
    // publishes destroyed. A moves == 0 temporary, including MSVC's stored
    // default value, must not.
    struct TransferProbe
    {
        std::atomic<bool> destroyed {false};
        std::atomic<bool> futureReadyInDestructor {false};
        std::function<bool()> isFutureReady;
    };
    struct ThrowOnPromiseMove
    {
        int moves {0};
        std::shared_ptr<TransferProbe> probe;

        ThrowOnPromiseMove() = default;
        explicit ThrowOnPromiseMove(std::shared_ptr<TransferProbe> probeIn)
            : probe(std::move(probeIn))
        {}
        ThrowOnPromiseMove(const ThrowOnPromiseMove&) = delete;
        ThrowOnPromiseMove& operator=(const ThrowOnPromiseMove&) = delete;
        ThrowOnPromiseMove(ThrowOnPromiseMove&& other)
            : moves(other.moves + 1)
            , probe(other.probe)
        {
            if (moves == 2) {
                throw std::runtime_error("move into promise");
            }
        }
        ThrowOnPromiseMove& operator=(ThrowOnPromiseMove&& other)
        {
            if (this == &other) {
                return *this;
            }
            // Throw before retaining probe. MSVC default-constructs the stored
            // promise value and move-assigns into it; taking probe first would
            // leave that value holding probe, and a shared_future captured by
            // the probe would cycle with the promise.
            if (other.moves + 1 == 2) {
                throw std::runtime_error("move into promise");
            }
            moves = other.moves + 1;
            probe = other.probe;
            return *this;
        }
        ~ThrowOnPromiseMove()
        {
            if (moves != 1 || !probe) {
                return;
            }
            // Drop the callback before calling it so its shared_future is not
            // retained by the probe. wait_for(0s) only reads the shared state.
            auto checkReady = std::exchange(probe->isFutureReady, {});
            if (checkReady && checkReady()) {
                probe->futureReadyInDestructor.store(true, std::memory_order_release);
            }
            probe->destroyed.store(true, std::memory_order_release);
        }
    };
    static_assert(std::is_move_assignable_v<ThrowOnPromiseMove>);

    {
        ThrowOnPromiseMove source {std::make_shared<TransferProbe>()};
        ThrowOnPromiseMove onceMoved(std::move(source));
        ASSERT_EQ(onceMoved.moves, 1);
        ThrowOnPromiseMove assigned;
        EXPECT_THROW(assigned = std::move(onceMoved), std::runtime_error);
    }

    auto probe = std::make_shared<TransferProbe>();
    auto* lane = doc()->executionLane();
    ASSERT_NE(lane, nullptr);
    // Install the readiness callback before the owner constructs the result,
    // and give the owner its own shared_future so the two threads never touch
    // the same instance.
    std::promise<void> startGate;
    auto startFuture = startGate.get_future();
    auto failed = lane->postToOwner([probe, start = std::move(startFuture)]() mutable {
        start.wait();
        return ThrowOnPromiseMove {probe};
    }).share();
    const auto observer = failed;
    probe->isFutureReady = [observer] {
        return observer.wait_for(0s) == std::future_status::ready;
    };
    startGate.set_value();

    ASSERT_EQ(failed.wait_for(tests::scaledTimeout(5s)), std::future_status::ready);
    EXPECT_TRUE(probe->destroyed.load(std::memory_order_acquire))
        << "optional result was not destroyed before future became ready";
    EXPECT_THROW(static_cast<void>(failed.get()), std::runtime_error);

    auto next = lane->postToOwner([] { return 42; });
    ASSERT_EQ(next.wait_for(tests::scaledTimeout(5s)), std::future_status::ready);
    EXPECT_EQ(next.get(), 42);
    EXPECT_TRUE(probe->destroyed.load(std::memory_order_acquire));
    EXPECT_FALSE(probe->futureReadyInDestructor.load(std::memory_order_acquire))
        << "future became ready before the optional result was destroyed";
}

TEST_F(DocumentExecutionLaneTest, DispatchPreservesCallableQualifiersOnOwnedCopy)
{
    struct Qualified
    {
        int operator()() & { return 11; }
        long operator()() const & { return 22; }
        int operator()() && { return 33; }
        long operator()() const && { return 44; }
    };
    struct MoveOnly
    {
        std::unique_ptr<int> value;
        int operator()() && { return *value; }
    };
    auto* lane = doc()->executionLane();
    ASSERT_NE(lane, nullptr);
    Qualified mutableFn;
    const Qualified constFn;
    EXPECT_EQ(lane->postToOwner(mutableFn).get(), 11);
    EXPECT_EQ(lane->postToOwner(constFn).get(), 22);
    EXPECT_EQ(lane->postToOwner(Qualified {}).get(), 33);
    EXPECT_EQ(lane->postToOwner(std::move(constFn)).get(), 44);
    EXPECT_EQ(lane->postToOwner(MoveOnly {std::make_unique<int>(44)}).get(), 44);
    EXPECT_EQ(lane->dispatchToOwner(mutableFn), 11);
    EXPECT_EQ(lane->dispatchToOwner(constFn), 22);
    EXPECT_EQ(lane->dispatchToOwner(Qualified {}), 33);
    EXPECT_EQ(lane->dispatchToOwner(std::move(constFn)), 44);
    auto ownerResults = lane->postToOwner([lane] {
        Qualified ownerMutable;
        const Qualified ownerConst;
        return std::array<long, 4> {lane->dispatchToOwner(ownerMutable),
                                    lane->dispatchToOwner(ownerConst),
                                    lane->dispatchToOwner(Qualified {}),
                                    lane->dispatchToOwner(std::move(ownerConst))};
    });
    const auto results = ownerResults.get();
    EXPECT_EQ(results[0], 11);
    EXPECT_EQ(results[1], 22);
    EXPECT_EQ(results[2], 33);
    EXPECT_EQ(results[3], 44);
}

TEST(MainThreadSignalConfigTest, anIncompleteSetOfHooksRunsCallbacksDirectly)
{
    using App::MainThreadSignalConfig;
    static bool serviced;
    serviced = false;

    // Without a service hook waiting only sleeps.
    EXPECT_FALSE(MainThreadSignalConfig::serviceMarshalledTasks(std::chrono::milliseconds(1)));

    MainThreadSignalConfig::setHooks([]() { return false; }, nullptr);
    MainThreadSignalConfig::setServiceHook([](std::chrono::milliseconds) { serviced = true; });
    const bool complete = MainThreadSignalConfig::hasHooks();
    const bool isMain = MainThreadSignalConfig::isMainThread();
    bool called = false;
    MainThreadSignalConfig::invoke([&called]() { called = true; }, true);
    const bool hadService =
        MainThreadSignalConfig::serviceMarshalledTasks(std::chrono::milliseconds(1));
    MainThreadSignalConfig::setServiceHook(nullptr);
    MainThreadSignalConfig::setHooks(nullptr, nullptr);

    EXPECT_FALSE(complete);
    EXPECT_FALSE(isMain);
    EXPECT_TRUE(called);
    EXPECT_TRUE(hadService);
    EXPECT_TRUE(serviced);
    EXPECT_TRUE(MainThreadSignalConfig::isMainThread());
}

TEST_F(DocumentExecutionLaneTest, DispatchDeliversReferencesAndExceptions)
{
    auto* lane = doc()->executionLane();
    ASSERT_NE(lane, nullptr);
    int target = 7;
    const auto reference = [&target](const bool fail) -> int& {
        if (fail) {
            throw std::runtime_error("reference");
        }
        return target;
    };
    EXPECT_EQ(&lane->postToOwner([&]() -> int& { return reference(false); }).get(), &target);
    EXPECT_EQ(&lane->dispatchToOwner([&]() -> int& { return reference(false); }), &target);
    EXPECT_THROW(lane->dispatchToOwner([&]() -> int& { return reference(true); }),
                 std::runtime_error);

    EXPECT_THROW(lane->dispatchToOwner([] { throw std::invalid_argument("void"); }),
                 std::invalid_argument);
    EXPECT_THROW(lane->dispatchToOwner([]() -> std::string { throw std::out_of_range("value"); }),
                 std::out_of_range);
    // A failed dispatch leaves the lane usable.
    EXPECT_EQ(lane->dispatchToOwner([] { return 3; }), 3);
}

TEST_F(DocumentExecutionLaneTest, OwnerThreadIsLaneThread)
{
    auto* lane = doc()->executionLane();
    ASSERT_NE(lane, nullptr);
    EXPECT_FALSE(App::Internal::DocumentExecutionLaneTestAccess::isCollaborationOwnerThread(
        *doc()));
    lane->dispatchToOwner([&] {
        EXPECT_TRUE(App::Internal::DocumentExecutionLaneTestAccess::isCollaborationOwnerThread(
            *doc()));
        EXPECT_EQ(std::this_thread::get_id(), lane->ownerThreadId());
    });
}

TEST_F(DocumentExecutionLaneTest, NotifyCloseWaitersReleasesLastLaneReferenceOutsideRegistryLock)
{
    const auto victimName = App::GetApplication().getUniqueDocumentName("notify-waiter-victim");
    auto* victimDoc = App::GetApplication().newDocument(victimName.c_str(), "testUser");
    ASSERT_NE(victimDoc, nullptr);
    auto victimLane = App::DocumentExecutionLane::find(
        victimDoc->executionHandle().identity().documentInstanceId);
    ASSERT_NE(victimLane, nullptr);
    victimDoc->shutdownExecutionLane();
    ASSERT_EQ(victimLane.use_count(), 1L);

    const auto expiredName = App::GetApplication().getUniqueDocumentName("notify-waiter-expired");
    auto* expiredDoc = App::GetApplication().newDocument(expiredName.c_str(), "testUser");
    ASSERT_NE(expiredDoc, nullptr);
    auto expiredLane = App::DocumentExecutionLane::find(
        expiredDoc->executionHandle().identity().documentInstanceId);
    ASSERT_NE(expiredLane, nullptr);
    expiredDoc->shutdownExecutionLane();
    ASSERT_EQ(expiredLane.use_count(), 1L);

    // Hold the expired lane's mutex so its destructor stops before unregistering
    // it: the registry still has the weak entry while lock() returns null. The
    // hook fires when the destructor starts, after the last strong reference is
    // gone and before it blocks on the held mutex.
    std::weak_ptr<App::DocumentExecutionLane> expiredWeak = expiredLane;
    auto expiredLock = App::Internal::DocumentExecutionLaneTestAccess::lockMutex(*expiredLane);
    std::promise<void> destructorEntered;
    auto destructorFuture = destructorEntered.get_future();
    expectedDestructorLane.store(expiredLane.get(), std::memory_order_release);
    destructorEnteredSignal.store(&destructorEntered, std::memory_order_release);
    App::Internal::DocumentExecutionLaneTestAccess::setDestructorEntryHook(
        &signalLaneDestructor);
    std::thread expiredDropper([lane = std::move(expiredLane)]() mutable { lane.reset(); });
    ASSERT_EQ(destructorFuture.wait_for(tests::scaledTimeout(5s)), std::future_status::ready);
    App::Internal::DocumentExecutionLaneTestAccess::setDestructorEntryHook(nullptr);
    expectedDestructorLane.store(nullptr, std::memory_order_release);
    ASSERT_TRUE(expiredWeak.expired());

    // Hold the victim lane's mutex so notify locks its weak reference and then
    // blocks inside notifyCloseAdmissionReleased() while owning a temporary
    // shared_ptr. Dropping the last other reference makes that temporary the
    // final owner, so the old code destroyed the lane under registry.mutex.
    auto victimLock = App::Internal::DocumentExecutionLaneTestAccess::lockMutex(*victimLane);
    std::promise<void> notifyHookRan;
    auto notifyHookFuture = notifyHookRan.get_future();
    expectedNotifyLane.store(victimLane.get(), std::memory_order_release);
    closeWaiterNotifySignal.store(&notifyHookRan, std::memory_order_release);
    App::Internal::DocumentExecutionLaneTestAccess::setCloseWaiterNotifyHook(
        &signalCloseWaiterNotify);
    std::promise<void> notified;
    auto notifiedFuture = notified.get_future();
    std::thread notifier([&notified] {
        App::notifyDocumentExecutionLaneCloseWaiters();
        notified.set_value();
    });
    ASSERT_EQ(notifyHookFuture.wait_for(tests::scaledTimeout(5s)), std::future_status::ready);
    App::Internal::DocumentExecutionLaneTestAccess::setCloseWaiterNotifyHook(nullptr);
    expectedNotifyLane.store(nullptr, std::memory_order_release);
    ASSERT_EQ(victimLane.use_count(), 2L);

    victimLane.reset();
    victimLock.unlock();
    if (notifiedFuture.wait_for(tests::scaledTimeout(30s)) != std::future_status::ready) {
        // The notifier is deadlocked in the lane destructor while holding the
        // registry mutex; leave the process without running fixture teardown.
        std::fprintf(stderr,
                     "notifyDocumentExecutionLaneCloseWaiters deadlocked destroying a lane\n");
        std::fflush(stderr);
        std::_Exit(1);
    }
    notifier.join();

    expiredLock.unlock();
    expiredDropper.join();
    ASSERT_TRUE(expiredWeak.expired());

    EXPECT_TRUE(App::GetApplication().closeDocument(victimName.c_str()));
    EXPECT_TRUE(App::GetApplication().closeDocument(expiredName.c_str()));
}

// A close that waits for a stable notification must let other threads write in
// the meantime, and must validate its revision fence again before the retry.
void DocumentExecutionLaneTest::expectDeferredClose(App::Document* closing, bool fenced)
{
    ASSERT_NE(closing, nullptr);
    const std::string closingName = closing->getName();
    auto handle = closing->executionHandle();
    auto* feature = dynamic_cast<App::FeatureTest*>(
        closing->addObject("App::FeatureTest", "RetryWriter"));
    ASSERT_NE(feature, nullptr);
    feature->Integer.setValue(1);
    auto command = makeKindCommand(App::DocumentCommandKind::Close);
    if (fenced) {
        command.expectedRevisions = closing->collaborationRevisions().capture(
            {App::DocumentRevisionKey::objectProperty("RetryWriter", "Integer")});
    }

    std::promise<void> stableEntered;
    auto stableEnteredFuture = stableEntered.get_future();
    std::promise<void> releaseStable;
    auto releaseStableFuture = releaseStable.get_future();
    bool entered = false;
    fastsignals::scoped_connection connection = closing->signalBecameStable.connect(
        [&](const App::Document&) {
            if (entered) {
                return;
            }
            entered = true;
            stableEntered.set_value();
            releaseStableFuture.wait();
        });

    std::thread stableEmitter([closing] {
        App::Internal::DocumentExecutionLaneTestAccess::emitStableNotification(*closing);
    });
    struct EmitterJoin
    {
        std::function<void()> finish;
        void releaseAndJoin()
        {
            finish();
        }
        ~EmitterJoin()
        {
            finish();
        }
    };
    bool released = false;
    EmitterJoin emitterJoin {[&] {
        if (!released) {
            released = true;
            releaseStable.set_value();
        }
        if (stableEmitter.joinable()) {
            stableEmitter.join();
        }
    }};

    ASSERT_EQ(stableEnteredFuture.wait_for(tests::scaledTimeout(5s)), std::future_status::ready);
    ASSERT_TRUE(App::Internal::DocumentExecutionLaneTestAccess::stableNotificationActive(*closing));

    std::promise<void> retryWaitEntered;
    auto retryWaitFuture = retryWaitEntered.get_future();
    closeRetryWaitSignal.store(&retryWaitEntered, std::memory_order_release);
    App::Internal::DocumentExecutionLaneTestAccess::setCloseRetryWaitHook(&signalCloseRetryWait);
    struct RetryWaitHookReset
    {
        ~RetryWaitHookReset()
        {
            App::Internal::DocumentExecutionLaneTestAccess::setCloseRetryWaitHook(nullptr);
            closeRetryWaitSignal.store(nullptr, std::memory_order_release);
        }
    } retryWaitHookReset;

    const auto outcome = handle.trySubmit(std::move(command));
    ASSERT_EQ(outcome.result, App::DocumentCommandSubmitResult::Accepted) << outcome.diagnostic;
    App::DocumentCommandHandle closeHandle(outcome.commandId, handle.identity());
    ASSERT_EQ(retryWaitFuture.wait_for(tests::scaledTimeout(5s)), std::future_status::ready)
        << "close did not wait for the stable notification to end";
    EXPECT_FALSE(closeHandle.status().terminal()) << closeHandle.status().diagnostic;
    EXPECT_NO_THROW(feature->Integer.setValue(2)) << "the waiting close kept the writer gate";
    EXPECT_EQ(feature->Integer.getValue(), 2);
    EXPECT_EQ(App::GetApplication().getDocument(closingName.c_str()), closing);

    emitterJoin.releaseAndJoin();
    ASSERT_TRUE(waitForTerminal(closeHandle, tests::scaledTimeout(5s)));
    const auto snapshot = closeHandle.status();
    if (fenced) {
        EXPECT_EQ(snapshot.state, App::DocumentCommandState::Failed) << snapshot.diagnostic;
        EXPECT_FALSE(snapshot.conflicts.empty());
        ASSERT_EQ(App::GetApplication().getDocument(closingName.c_str()), closing);
        EXPECT_NO_THROW(feature->Integer.setValue(3));
        return;
    }
    EXPECT_EQ(snapshot.state, App::DocumentCommandState::Completed) << snapshot.diagnostic;
    EXPECT_EQ(App::GetApplication().getDocument(closingName.c_str()), nullptr);
}

TEST_F(DocumentExecutionLaneTest, DeferredCloseWaitsForStableNotificationEnd)
{
    const std::string name = doc()->getName();
    expectDeferredClose(doc(), false);
    if (!App::GetApplication().getDocument(name.c_str())) {
        _doc = nullptr;
    }
}

TEST_F(DocumentExecutionLaneTest, DeferredCloseRejectsRevisionsChangedDuringItsWait)
{
    expectDeferredClose(doc(), true);
}

TEST_F(DocumentExecutionLaneTest, TrySubmitAcceptsRecompute)
{
    auto handle = doc()->executionHandle();
    const auto outcome = handle.trySubmit(makeRecomputeCommand("lane-test-recompute"));
    EXPECT_EQ(outcome.result, App::DocumentCommandSubmitResult::Accepted);
    EXPECT_NE(outcome.commandId, 0U);

    App::DocumentCommandHandle commandHandle(outcome.commandId, handle.identity());
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    App::DocumentCommandSnapshot snapshot;
    do {
        snapshot = commandHandle.status();
        if (snapshot.terminal()) {
            break;
        }
        std::this_thread::sleep_for(5ms);
    } while (std::chrono::steady_clock::now() < deadline);

    ASSERT_EQ(snapshot.state, App::DocumentCommandState::Completed) << snapshot.diagnostic;
    ASSERT_TRUE(snapshot.recompute);
    EXPECT_EQ(snapshot.recompute->state, App::DocumentCommandRecomputeState::Completed);
    App::RecomputeHandle direct(*doc(), snapshot.recompute->id);
    EXPECT_EQ(direct.status().state, App::DocumentRecomputeState::Completed);
}

TEST_F(DocumentExecutionLaneTest, NamedRecomputeRejectsMissingTargetsBeforeAnyExecution)
{
    auto* feature = dynamic_cast<App::FeatureTest*>(
        doc()->addObject("App::FeatureTest", "ExistingTarget"));
    ASSERT_NE(feature, nullptr);
    auto execution = doc()->executionHandle();
    const auto initialCount = feature->ExecCount.getValue();

    for (const auto& names : std::vector<std::vector<std::string>> {
             {"MissingTarget"}, {"ExistingTarget", "MissingTarget"}}) {
        auto command = makeRecomputeCommand("");
        command.recompute->featureIds = names;
        command.recompute->force = true;
        const auto outcome = execution.trySubmit(std::move(command));
        ASSERT_EQ(outcome.result, App::DocumentCommandSubmitResult::Accepted) << outcome.diagnostic;
        App::DocumentCommandHandle receipt(outcome.commandId, execution.identity());
        ASSERT_TRUE(waitForTerminal(receipt, tests::scaledTimeout(30s)));
        EXPECT_EQ(receipt.status().state, App::DocumentCommandState::Failed);
        EXPECT_NE(receipt.status().diagnostic.find("MissingTarget"), std::string::npos);
        EXPECT_EQ(feature->ExecCount.getValue(), initialCount);
    }

    auto all = makeRecomputeCommand("");
    all.recompute->force = true;
    const auto outcome = execution.trySubmit(std::move(all));
    ASSERT_EQ(outcome.result, App::DocumentCommandSubmitResult::Accepted) << outcome.diagnostic;
    App::DocumentCommandHandle receipt(outcome.commandId, execution.identity());
    ASSERT_TRUE(waitForTerminal(receipt, tests::scaledTimeout(30s)));
    EXPECT_EQ(receipt.status().state, App::DocumentCommandState::Completed)
        << receipt.status().diagnostic;
    EXPECT_EQ(feature->ExecCount.getValue(), initialCount + 1);
}

TEST_F(DocumentExecutionLaneTest, NamedRecomputeRejectsRemovedOrReplacedQueuedTarget)
{
    auto* unrelated = dynamic_cast<App::FeatureTest*>(
        doc()->addObject("App::FeatureTest", "Unaffected"));
    ASSERT_NE(unrelated, nullptr);
    const auto unrelatedCount = unrelated->ExecCount.getValue();
    auto execution = doc()->executionHandle();
    std::atomic<int> beforeRecompute {0};
    ::fastsignals::scoped_connection connection = doc()->signalBeforeRecompute.connect(
        [&](const App::Document&) { beforeRecompute.fetch_add(1, std::memory_order_relaxed); });

    for (const bool replace : {false, true}) {
        auto* target = doc()->addObject("App::FeatureTest", "QueuedTarget");
        ASSERT_NE(target, nullptr);
        auto command = makeRecomputeCommand("queued-target");
        command.recompute->featureIds = {"Unaffected", "QueuedTarget"};
        command.recompute->force = true;
        auto retry = command;
        App::DocumentCommandSubmitOutcome outcome;
        App::DocumentCommandSubmitOutcome retryOutcome;
        App::FeatureTest* replacement = nullptr;
        doc()->executionLane()->dispatchToOwner([&] {
            outcome = execution.trySubmit(std::move(command));
            doc()->removeObject("QueuedTarget");
            if (replace) {
                replacement = dynamic_cast<App::FeatureTest*>(
                    doc()->addObject("App::FeatureTest", "QueuedTarget"));
                retryOutcome = execution.trySubmit(std::move(retry));
            }
        });
        ASSERT_EQ(outcome.result, App::DocumentCommandSubmitResult::Accepted) << outcome.diagnostic;
        if (replace) {
            ASSERT_NE(replacement, nullptr);
            EXPECT_EQ(retryOutcome.result, App::DocumentCommandSubmitResult::Busy);
        }
        App::DocumentCommandHandle receipt(outcome.commandId, execution.identity());
        ASSERT_TRUE(waitForTerminal(receipt, tests::scaledTimeout(30s)));
        const auto snapshot = receipt.status();
        EXPECT_EQ(snapshot.state, App::DocumentCommandState::Failed) << snapshot.diagnostic;
        EXPECT_FALSE(snapshot.conflicts.empty());
        EXPECT_EQ(beforeRecompute.load(std::memory_order_relaxed), 0);
        EXPECT_EQ(unrelated->ExecCount.getValue(), unrelatedCount);
        if (replacement) {
            EXPECT_EQ(replacement->ExecCount.getValue(), 0);
            doc()->removeObject("QueuedTarget");
        }
    }
}

TEST_F(DocumentExecutionLaneTest, NamedRecomputeValidatesCallerObservationsBeforeJoining)
{
    auto execution = doc()->executionHandle();
    auto invalid = makeRecomputeCommand("");
    invalid.recompute->featureIds = {""};
    EXPECT_EQ(execution.trySubmit(std::move(invalid)).result,
              App::DocumentCommandSubmitResult::Unsupported);

    ASSERT_NE(doc()->addObject("App::FeatureTest", "ObservedTarget"), nullptr);
    auto command = makeRecomputeCommand("observed-target");
    command.recompute->featureIds = {"ObservedTarget"};
    command.expectedRevisions = doc()->collaborationRevisions().capture(
        {App::DocumentRevisionKey::objectExistence("ObservedTarget")});
    auto retry = command;
    App::DocumentCommandSubmitOutcome first;
    App::DocumentCommandSubmitOutcome second;
    doc()->executionLane()->dispatchToOwner([&] {
        first = execution.trySubmit(std::move(command));
        doc()->removeObject("ObservedTarget");
        second = execution.trySubmit(std::move(retry));
    });
    ASSERT_EQ(first.result, App::DocumentCommandSubmitResult::Accepted);
    EXPECT_EQ(second.result, App::DocumentCommandSubmitResult::Conflict);
    EXPECT_FALSE(second.conflicts.empty());
    App::DocumentCommandHandle receipt(first.commandId, execution.identity());
    ASSERT_TRUE(waitForTerminal(receipt, tests::scaledTimeout(30s)));
    EXPECT_EQ(receipt.status().state, App::DocumentCommandState::Failed);
}

TEST_F(DocumentExecutionLaneTest, SkipRecomputePreservesAdmissionId)
{
    auto handle = doc()->executionHandle();
    App::DocumentCommandSubmitOutcome outcome;
    App::DocumentCommandSnapshot admitted;
    auto skipped = std::make_shared<std::atomic<unsigned>>(0);
    ::fastsignals::scoped_connection skipConnection = doc()->signalSkipRecompute.connect(
        [skipped](const App::Document&, const std::vector<App::DocumentObject*>&) { ++*skipped; });
    // Keep the owner in this dispatch until the admission observation is read.
    doc()->executionLane()->dispatchToOwner([&] {
        doc()->setStatus(App::Document::SkipRecompute, true);
        outcome = handle.trySubmit(makeRecomputeCommand("skip-admission"));
        if (outcome.result == App::DocumentCommandSubmitResult::Accepted) {
            admitted = App::DocumentCommandHandle(outcome.commandId, handle.identity()).status();
        }
    });
    ASSERT_EQ(outcome.result, App::DocumentCommandSubmitResult::Accepted);
    ASSERT_TRUE(admitted.recompute.has_value());
    ASSERT_NE(admitted.recompute->id, 0U);
    EXPECT_EQ(admitted.state, App::DocumentCommandState::Running);
    const auto admissionId = static_cast<App::DocumentRecomputeId>(admitted.recompute->id);
    App::RecomputeHandle publicHandle(*doc(), admissionId);

    App::DocumentCommandHandle command(outcome.commandId, handle.identity());
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    auto terminal = command.status();
    while (!terminal.terminal() && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::yield();
        terminal = command.status();
    }
    ASSERT_EQ(terminal.state, App::DocumentCommandState::Completed) << terminal.diagnostic;
    ASSERT_TRUE(terminal.recompute.has_value());
    EXPECT_EQ(terminal.recompute->id, admitted.recompute->id);
    EXPECT_EQ(terminal.recompute->state, App::DocumentCommandRecomputeState::Completed);
    EXPECT_EQ(terminal.recompute->totalFeatures, 0U);
    EXPECT_EQ(skipped->load(), 1U);

    const auto observed = publicHandle.status();
    EXPECT_EQ(publicHandle.id(), admissionId);
    EXPECT_EQ(observed.id, admissionId);
    EXPECT_EQ(observed.state, App::DocumentRecomputeState::Completed) << observed.diagnostic;
    EXPECT_EQ(observed.totalFeatures, 0U);
    const auto job = doc()->recomputeCoordinator().status(admissionId);
    ASSERT_TRUE(job.has_value());
    EXPECT_EQ(job->id, admissionId);
    EXPECT_EQ(job->state, App::DocumentRecomputeState::Completed);

    skipConnection.disconnect();
    closeDocumentAllowingLaneWait(_docName.c_str());
    ASSERT_EQ(App::GetApplication().getDocument(_docName.c_str()), nullptr);
    _doc = nullptr;
    const auto closed = publicHandle.status();
    EXPECT_EQ(closed.id, admissionId);
    EXPECT_EQ(closed.state, App::DocumentRecomputeState::Cancelled);
    EXPECT_EQ(closed.diagnostic, "recompute document is no longer live");
}

TEST_F(DocumentExecutionLaneTest, IdenticalRecomputeSharesHandle)
{
    // An empty document can finish the first recompute before the second
    // trySubmit. Hold that command until this admission has been checked.
    _blocking->reset();
    auto handle = doc()->executionHandle();
    const auto first = handle.trySubmit(makeLaneBlockingRecomputeCommand());
    ASSERT_EQ(first.result, App::DocumentCommandSubmitResult::Accepted);
    ASSERT_TRUE(_blocking->waitUntilStarted());

    const auto second = handle.trySubmit(makeLaneBlockingRecomputeCommand());
    EXPECT_EQ(second.result, App::DocumentCommandSubmitResult::Accepted);
    EXPECT_EQ(second.commandId, first.commandId);
    _blocking->release();
}

TEST_F(DocumentExecutionLaneTest, RecomputeWithSameKeyAndOptionsCoalesces)
{
    _blocking->reset();
    auto handle = doc()->executionHandle();
    const auto first = handle.trySubmit(
        makeLaneBlockingRecomputeCommand(App::Document::DepNoCycle));
    ASSERT_EQ(first.result, App::DocumentCommandSubmitResult::Accepted);
    ASSERT_TRUE(_blocking->waitUntilStarted());

    const auto second = handle.trySubmit(
        makeLaneBlockingRecomputeCommand(App::Document::DepNoCycle));
    EXPECT_EQ(second.result, App::DocumentCommandSubmitResult::Accepted);
    EXPECT_EQ(second.commandId, first.commandId);
    _blocking->release();
}

TEST_F(DocumentExecutionLaneTest, RecomputeWithSameKeyButDifferentOptionsReturnsBusy)
{
    _blocking->reset();
    auto handle = doc()->executionHandle();
    const auto first = handle.trySubmit(makeLaneBlockingRecomputeCommand());
    ASSERT_EQ(first.result, App::DocumentCommandSubmitResult::Accepted);
    ASSERT_TRUE(_blocking->waitUntilStarted());

    const auto second = handle.trySubmit(
        makeLaneBlockingRecomputeCommand(App::Document::DepNoCycle));
    EXPECT_EQ(second.result, App::DocumentCommandSubmitResult::Busy);
    EXPECT_NE(second.commandId, first.commandId);
    _blocking->release();
}

TEST_F(DocumentExecutionLaneTest, SameKeyUnequalRecomputeInputsAreBusyBeforeEffects)
{
    auto* blocker = dynamic_cast<App::FeatureTestAsyncBlocker*>(
        doc()->addObject("App::FeatureTestAsyncBlocker", "CoalescingBlocker"));
    auto* companion = dynamic_cast<App::FeatureTest*>(
        doc()->addObject("App::FeatureTest", "CoalescingCompanion"));
    auto* target = dynamic_cast<App::FeatureTest*>(
        doc()->addObject("App::FeatureTest", "CoalescingTarget"));
    ASSERT_NE(blocker, nullptr);
    ASSERT_NE(companion, nullptr);
    ASSERT_NE(target, nullptr);
    App::FeatureTestAsyncBlocker::resetBlocker();
    struct ReleaseBlocker {
        ~ReleaseBlocker() { App::FeatureTestAsyncBlocker::releaseBlocker(); }
    } releaseBlocker;
    blocker->touch();
    const auto initialExecutions = target->ExecCount.getValue();
    auto handle = doc()->executionHandle();
    auto firstCommand = makeRecomputeCommand("explicit-recompute-key");
    firstCommand.recompute->featureIds = {"CoalescingBlocker", "CoalescingCompanion"};
    const auto structureKey = App::DocumentRevisionKey::documentStructure();
    const auto objectKey = App::DocumentRevisionKey::objectProperty("CoalescingTarget", "ExecCount");
    firstCommand.expectedRevisions.emplace_back(
        structureKey, doc()->collaborationRevisions().current(structureKey));
    firstCommand.expectedRevisions.emplace_back(
        objectKey, doc()->collaborationRevisions().current(objectKey));

    const auto first = handle.trySubmit(firstCommand);
    ASSERT_TRUE(first.accepted());
    ASSERT_NE(first.commandId, 0U);
    ASSERT_TRUE(App::FeatureTestAsyncBlocker::waitUntilStarted(5s));
    const auto identical = handle.trySubmit(firstCommand);
    EXPECT_TRUE(identical.accepted());
    EXPECT_EQ(identical.commandId, first.commandId);

    auto differentFeatures = firstCommand;
    differentFeatures.recompute->featureIds = {"CoalescingBlocker", "CoalescingTarget"};
    auto differentOrder = firstCommand;
    std::reverse(differentOrder.recompute->featureIds.begin(),
                 differentOrder.recompute->featureIds.end());
    auto differentForce = firstCommand;
    differentForce.recompute->force = true;
    auto differentOptions = firstCommand;
    differentOptions.recompute->options = App::Document::DepNoCycle;
    auto differentFence = firstCommand;
    differentFence.recompute->refreshRevisionFenceAfterEachCommit = true;
    auto differentSnapshots = firstCommand;
    differentSnapshots.recompute->declaresCrossDocumentSnapshots = true;
    auto differentRevision = firstCommand;
    ++differentRevision.expectedRevisions[0].revision;
    auto differentRevisionKey = firstCommand;
    differentRevisionKey.expectedRevisions[0].key = App::DocumentRevisionKey::unknownModelMutation();
    auto differentRevisionSubject = firstCommand;
    differentRevisionSubject.expectedRevisions[1].key.subject = "CoalescingCompanion";
    auto differentRevisionProperty = firstCommand;
    differentRevisionProperty.expectedRevisions[1].key.propertyName = "ExecResult";
    auto differentObservationOrder = firstCommand;
    std::reverse(differentObservationOrder.expectedRevisions.begin(),
                 differentObservationOrder.expectedRevisions.end());
    auto missingObservation = firstCommand;
    missingObservation.expectedRevisions.pop_back();
    const std::vector<std::pair<const char*, App::DocumentCommand>> variants {
        {"feature IDs", differentFeatures}, {"feature order", differentOrder},
        {"force", differentForce}, {"options", differentOptions},
        {"fence policy", differentFence}, {"cross-document snapshots", differentSnapshots},
        {"expected revision", differentRevision}, {"revision kind", differentRevisionKey},
        {"revision subject", differentRevisionSubject}, {"revision property", differentRevisionProperty},
        {"observation order", differentObservationOrder}, {"missing observation", missingObservation}
    };
    std::atomic<int> beforeRecompute {0};
    fastsignals::scoped_connection beforeConnection = doc()->signalBeforeRecompute.connect(
        [&](const App::Document&) { beforeRecompute.fetch_add(1, std::memory_order_relaxed); });
    for (const auto& [label, command] : variants) {
        SCOPED_TRACE(label);
        const auto rejected = handle.trySubmit(command);
        EXPECT_EQ(rejected.result, App::DocumentCommandSubmitResult::Busy);
        EXPECT_EQ(rejected.commandId, 0U);
    }
    EXPECT_EQ(beforeRecompute.load(std::memory_order_relaxed), 0);
    EXPECT_EQ(target->ExecCount.getValue(), initialExecutions);

    App::FeatureTestAsyncBlocker::releaseBlocker();
    App::DocumentCommandHandle firstReceipt(first.commandId, handle.identity());
    ASSERT_TRUE(waitForTerminal(firstReceipt, 30s));
    ASSERT_EQ(firstReceipt.status().state, App::DocumentCommandState::Completed);
    EXPECT_EQ(target->ExecCount.getValue(), initialExecutions);
    auto retryCommand = differentFeatures;
    retryCommand.recompute->force = true;
    // Fence enforcement is separate; the retry does not depend on stale observations.
    retryCommand.expectedRevisions.clear();
    const auto retry = handle.trySubmit(retryCommand);
    ASSERT_TRUE(retry.accepted());
    EXPECT_NE(retry.commandId, first.commandId);
    App::DocumentCommandHandle retryReceipt(retry.commandId, handle.identity());
    ASSERT_TRUE(waitForTerminal(retryReceipt, 30s));
    EXPECT_EQ(retryReceipt.status().state, App::DocumentCommandState::Completed);
    EXPECT_EQ(target->ExecCount.getValue(), initialExecutions + 1);
}

TEST_F(DocumentExecutionLaneTest, EmptyRecomputeKeyDoesNotJoinActiveRequest)
{
    auto* blocker = dynamic_cast<App::FeatureTestAsyncBlocker*>(
        doc()->addObject("App::FeatureTestAsyncBlocker", "UnkeyedCoalescingBlocker"));
    ASSERT_NE(blocker, nullptr);
    App::FeatureTestAsyncBlocker::resetBlocker();
    struct ReleaseBlocker {
        ~ReleaseBlocker() { App::FeatureTestAsyncBlocker::releaseBlocker(); }
    } releaseBlocker;
    blocker->touch();
    auto handle = doc()->executionHandle();
    auto command = makeRecomputeCommand("");
    command.recompute->featureIds = {"UnkeyedCoalescingBlocker"};
    const auto first = handle.trySubmit(command);
    ASSERT_TRUE(first.accepted());
    ASSERT_TRUE(App::FeatureTestAsyncBlocker::waitUntilStarted(5s));
    const auto second = handle.trySubmit(command);
    EXPECT_EQ(second.result, App::DocumentCommandSubmitResult::Busy);
    EXPECT_EQ(second.commandId, 0U);
    App::FeatureTestAsyncBlocker::releaseBlocker();
    App::DocumentCommandHandle receipt(first.commandId, handle.identity());
    ASSERT_TRUE(waitForTerminal(receipt, 30s));
    EXPECT_EQ(receipt.status().state, App::DocumentCommandState::Completed);
}

TEST_F(DocumentExecutionLaneTest, EditReturnsBusyWhileRecomputeActive)
{
    _blocking->reset();
    auto handle = doc()->executionHandle();
    const auto accepted = handle.trySubmit(makeLaneBlockingRecomputeCommand());
    ASSERT_EQ(accepted.result, App::DocumentCommandSubmitResult::Accepted);
    ASSERT_TRUE(_blocking->waitUntilStarted());

    App::DocumentCommand edit;
    edit.kind = App::DocumentCommandKind::Edit;
    edit.document = handle.identity();
    const auto busy = handle.trySubmit(std::move(edit));
    EXPECT_EQ(busy.result, App::DocumentCommandSubmitResult::Busy);
    _blocking->release();
}

TEST_F(DocumentExecutionLaneTest, StatusObservationReturnsStableIdentity)
{
    auto handle = doc()->executionHandle();
    const auto outcome = handle.trySubmit(makeRecomputeCommand("status-observation"));
    ASSERT_EQ(outcome.result, App::DocumentCommandSubmitResult::Accepted);

    App::DocumentCommandHandle commandHandle(outcome.commandId, handle.identity());
    const auto first = commandHandle.status();
    const auto second = commandHandle.status();
    EXPECT_EQ(first.id, second.id);
    EXPECT_EQ(first.document, second.document);
    EXPECT_NE(first.state, App::DocumentCommandState::Failed);
}

TEST_F(DocumentExecutionLaneTest, PureConversionRecomputeAffinityRoundTrip)
{
    auto* lane = doc()->executionLane();
    ASSERT_NE(lane, nullptr);
    App::DocumentRecomputeSnapshot input;
    input.ownerThreadFeatures = 1;
    input.features.resize(2);
    input.features[0].featureId = "owner";
    input.features[0].ownerThreadExecution = true;
    input.features[1].featureId = "worker";
    input.features[1].ownerThreadExecution = false;
    const auto observation = App::Internal::DocumentExecutionLaneTestAccess::observe(*lane, input);
    EXPECT_EQ(observation.ownerThreadFeatures, 1U);
    ASSERT_EQ(observation.features.size(), 2U);
    EXPECT_TRUE(observation.features[0].ownerThreadExecution);
    EXPECT_FALSE(observation.features[1].ownerThreadExecution);
    const auto restored = App::Internal::DocumentExecutionLaneTestAccess::restore(*lane, observation);
    EXPECT_EQ(restored.ownerThreadFeatures, 1U);
    ASSERT_EQ(restored.features.size(), 2U);
    EXPECT_TRUE(restored.features[0].ownerThreadExecution);
    EXPECT_FALSE(restored.features[1].ownerThreadExecution);

    input.ownerThreadFeatures = 0;
    input.features[0].ownerThreadExecution = false;
    const auto workerObservation =
        App::Internal::DocumentExecutionLaneTestAccess::observe(*lane, input);
    const auto workerRestored =
        App::Internal::DocumentExecutionLaneTestAccess::restore(*lane, workerObservation);
    EXPECT_EQ(workerObservation.ownerThreadFeatures, 0U);
    EXPECT_EQ(workerRestored.ownerThreadFeatures, 0U);
    ASSERT_EQ(workerRestored.features.size(), 2U);
    EXPECT_FALSE(workerRestored.features[0].ownerThreadExecution);
    EXPECT_FALSE(workerRestored.features[1].ownerThreadExecution);
}

TEST_F(DocumentExecutionLaneTest, CancelRemainsCallableWhileActive)
{
    _blocking->reset();
    auto handle = doc()->executionHandle();
    const auto outcome = handle.trySubmit(makeLaneBlockingRecomputeCommand());
    ASSERT_EQ(outcome.result, App::DocumentCommandSubmitResult::Accepted);
    ASSERT_TRUE(_blocking->waitUntilStarted());

    App::DocumentCommandHandle commandHandle(outcome.commandId, handle.identity());
    EXPECT_TRUE(commandHandle.cancel("test cancellation"));
    // The stall ignores the operation stop token; release it so cancellation
    // can reach a terminal state.
    _blocking->release();
    ASSERT_TRUE(waitForTerminal(commandHandle));
    const auto snapshot = commandHandle.status();
    EXPECT_TRUE(snapshot.state == App::DocumentCommandState::Cancelling
                || snapshot.state == App::DocumentCommandState::Cancelled
                || snapshot.state == App::DocumentCommandState::Failed);

    waitForApplicationClosePermitted(doc()->executionLane());
    ASSERT_TRUE(doc()->executionLane()->permitsApplicationClose());
    ASSERT_TRUE(App::GetApplication().closeDocument(_docName.c_str()));
    _doc = nullptr;
}

TEST_F(DocumentExecutionLaneTest, TrySubmitAcceptsUndoWhenIdle)
{
    auto* feature = dynamic_cast<App::FeatureTest*>(
        doc()->addObject("App::FeatureTest", "LaneUndo"));
    ASSERT_NE(feature, nullptr);

    doc()->openTransaction("lane-undo-first");
    feature->Integer.setValue(10);
    doc()->commitTransaction();
    doc()->openTransaction("lane-undo-second");
    feature->Integer.setValue(20);
    doc()->commitTransaction();
    ASSERT_EQ(feature->Integer.getValue(), 20);

    auto handle = doc()->executionHandle();
    const auto outcome = handle.trySubmit(makeKindCommand(App::DocumentCommandKind::Undo));
    ASSERT_EQ(outcome.result, App::DocumentCommandSubmitResult::Accepted);

    App::DocumentCommandHandle commandHandle(outcome.commandId, handle.identity());
    ASSERT_TRUE(waitForTerminal(commandHandle));
    EXPECT_EQ(commandHandle.status().state, App::DocumentCommandState::Completed);
    EXPECT_EQ(feature->Integer.getValue(), 10);
}

TEST_F(DocumentExecutionLaneTest, TrySubmitAcceptsSaveWhenIdle)
{
    auto handle = doc()->executionHandle();
    const auto outcome = handle.trySubmit(makeKindCommand(App::DocumentCommandKind::Save));
    ASSERT_EQ(outcome.result, App::DocumentCommandSubmitResult::Accepted);

    App::DocumentCommandHandle commandHandle(outcome.commandId, handle.identity());
    ASSERT_TRUE(waitForTerminal(commandHandle));
    const auto snapshot = commandHandle.status();
    EXPECT_TRUE(snapshot.terminal());
    EXPECT_NE(snapshot.state, App::DocumentCommandState::Running);
}

TEST_F(DocumentExecutionLaneTest, UndoReturnsBusyWhileRecomputeActive)
{
    _blocking->reset();
    auto handle = doc()->executionHandle();
    const auto accepted = handle.trySubmit(makeLaneBlockingRecomputeCommand());
    ASSERT_EQ(accepted.result, App::DocumentCommandSubmitResult::Accepted);
    ASSERT_TRUE(_blocking->waitUntilStarted());

    const auto busy = handle.trySubmit(makeKindCommand(App::DocumentCommandKind::Undo));
    EXPECT_EQ(busy.result, App::DocumentCommandSubmitResult::Busy);
    _blocking->release();
}

TEST_F(DocumentExecutionLaneTest, SaveReturnsBusyWhileRecomputeActive)
{
    _blocking->reset();
    auto handle = doc()->executionHandle();
    const auto accepted = handle.trySubmit(makeLaneBlockingRecomputeCommand());
    ASSERT_EQ(accepted.result, App::DocumentCommandSubmitResult::Accepted);
    ASSERT_TRUE(_blocking->waitUntilStarted());

    const auto busy = handle.trySubmit(makeKindCommand(App::DocumentCommandKind::Save));
    EXPECT_EQ(busy.result, App::DocumentCommandSubmitResult::Busy);
    _blocking->release();
}

TEST_F(DocumentExecutionLaneTest, RecomputeHandleStatusDoesNotBlockNonOwner)
{
    auto* feature = dynamic_cast<App::FeatureTest*>(
        doc()->addObject("App::FeatureTest", "LaneStatus"));
    ASSERT_NE(feature, nullptr);
    feature->touch();

    auto handle = doc()->executionHandle();
    const auto outcome = handle.trySubmit(makeRecomputeCommand("status-non-owner"));
    ASSERT_EQ(outcome.result, App::DocumentCommandSubmitResult::Accepted);

    App::DocumentCommandHandle commandHandle(outcome.commandId, handle.identity());
    const auto snapshot = commandHandle.status();
    ASSERT_TRUE(snapshot.recompute);
    ASSERT_NE(snapshot.recompute->id, 0U);
    const App::DocumentRecomputeId recomputeId =
        static_cast<App::DocumentRecomputeId>(snapshot.recompute->id);

    std::atomic<bool> statusReturned {false};
    std::jthread observer([&] {
        App::RecomputeHandle recomputeHandle(*doc(), recomputeId);
        static_cast<void>(recomputeHandle.status());
        statusReturned.store(true, std::memory_order_release);
    });

    const auto statusDeadline = std::chrono::steady_clock::now() + 200ms;
    while (!statusReturned.load(std::memory_order_acquire)
           && std::chrono::steady_clock::now() < statusDeadline) {
        std::this_thread::sleep_for(1ms);
    }
    EXPECT_TRUE(statusReturned.load(std::memory_order_acquire));
}

TEST_F(DocumentExecutionLaneTest, LaneStallRecomputePreservesAdmissionId)
{
    _blocking->reset();
    App::DocumentRecomputeId admittedId {0};
    auto* lane = doc()->executionLane();
    ASSERT_NE(lane, nullptr);
    auto command = lane->dispatchToOwner([&] {
        auto execution = doc()->executionHandle();
        const auto outcome = execution.trySubmit(makeLaneBlockingRecomputeCommand());
        if (outcome.result != App::DocumentCommandSubmitResult::Accepted) {
            throw std::runtime_error("blocking lane recompute was not accepted");
        }
        App::DocumentCommandHandle admitted(outcome.commandId, execution.identity());
        const auto snapshot = admitted.status();
        if (!snapshot.recompute || snapshot.recompute->id == 0) {
            throw std::runtime_error("blocking lane recompute has no admission id");
        }
        admittedId = static_cast<App::DocumentRecomputeId>(snapshot.recompute->id);
        EXPECT_FALSE(doc()->recomputeCoordinator().status(admittedId).has_value());
        return admitted;
    });

    ASSERT_TRUE(_blocking->waitUntilStarted(tests::scaledTimeout(5s)));
    const auto job = doc()->recomputeCoordinator().status(admittedId);
    ASSERT_TRUE(job.has_value());
    EXPECT_EQ(job->id, admittedId);
    EXPECT_FALSE(job->terminal());
    _blocking->release();
    ASSERT_TRUE(waitForTerminal(command, tests::scaledTimeout(5s)));
    const auto snapshot = command.status();
    ASSERT_TRUE(snapshot.recompute);
    EXPECT_EQ(snapshot.recompute->id, admittedId);
    const auto completed = App::RecomputeHandle(*doc(), admittedId).wait(0ms);
    EXPECT_EQ(completed.id, admittedId);
    EXPECT_EQ(completed.state, App::DocumentRecomputeState::Completed);
}

TEST_F(DocumentExecutionLaneTest, RecomputeHandleWaitDoesNotDeadlockNonOwner)
{
    _blocking->reset();

    auto handle = doc()->executionHandle();
    const auto outcome = handle.trySubmit(makeLaneBlockingRecomputeCommand());
    ASSERT_EQ(outcome.result, App::DocumentCommandSubmitResult::Accepted);
    ASSERT_TRUE(_blocking->waitUntilStarted(5s));

    App::DocumentCommandHandle commandHandle(outcome.commandId, handle.identity());
    const auto idSnapshot = commandHandle.status();
    ASSERT_TRUE(idSnapshot.recompute);
    ASSERT_NE(idSnapshot.recompute->id, 0U);
    const App::DocumentRecomputeId recomputeId =
        static_cast<App::DocumentRecomputeId>(idSnapshot.recompute->id);

    std::atomic<bool> waitReturned {false};
    std::jthread waiter([&] {
        App::RecomputeHandle recomputeHandle(*doc(), recomputeId);
        static_cast<void>(recomputeHandle.wait(500ms));
        waitReturned.store(true, std::memory_order_release);
    });

    const auto deadline = std::chrono::steady_clock::now() + 2s;
    while (!waitReturned.load(std::memory_order_acquire)
           && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(5ms);
    }
    EXPECT_TRUE(waitReturned.load(std::memory_order_acquire));

    _blocking->release();
}

TEST_F(DocumentExecutionLaneTest, ActiveRecomputeWaitRespectsIdsAndDeadlines)
{
    auto* lane = doc()->executionLane();
    ASSERT_NE(lane, nullptr);
    EXPECT_FALSE(lane->waitForActiveRecompute(0, std::chrono::steady_clock::now() + 1s));

    auto [command, id] = startBlockedRecompute();
    EXPECT_FALSE(lane->waitForActiveRecompute(0, std::chrono::steady_clock::now() + 1s));
    App::RecomputeHandle recompute(*doc(), id);
    EXPECT_FALSE(recompute.wait(-1ms).terminal());
    // A non-GUI caller may wait even inside a blocking-invoke scope.
    {
        App::MainThreadSignalConfig::BlockingInvokeScope notification;
        const auto started = std::chrono::steady_clock::now();
        EXPECT_FALSE(recompute.wait(20ms).terminal());
        EXPECT_GE(std::chrono::steady_clock::now() - started, 20ms);
    }
    EXPECT_FALSE(command.status().terminal());

    _blocking->release();
    ASSERT_TRUE(waitForTerminal(command, tests::scaledTimeout(5s)));
    EXPECT_FALSE(lane->waitForActiveRecompute(id, std::chrono::steady_clock::now() + 1s));
    EXPECT_TRUE(recompute.wait(0ms).terminal());
}

TEST_F(DocumentExecutionLaneTest, IdleDispatchWaitsForActiveRecomputeToFinish)
{
    auto [command, id] = startBlockedRecompute();
    auto* lane = doc()->executionLane();
    auto deferred = lane->postToOwnerWhenIdle([command] { return command.status(); });
    auto ordinary = lane->postToOwner([command] { return command.status(); });

    ASSERT_EQ(ordinary.wait_for(tests::scaledTimeout(5s)), std::future_status::ready);
    EXPECT_FALSE(ordinary.get().terminal());
    EXPECT_EQ(deferred.wait_for(0ms), std::future_status::timeout);

    _blocking->release();
    ASSERT_EQ(deferred.wait_for(tests::scaledTimeout(5s)), std::future_status::ready);
    EXPECT_EQ(deferred.get().state, App::DocumentCommandState::Completed);
}

TEST_F(DocumentExecutionLaneTest, ActiveRecomputeWaitOnOwnerReturnsWithoutBlockingThePump)
{
    auto [command, id] = startBlockedRecompute();
    auto observed = doc()->executionLane()->postToOwner([document = doc(), id] {
        App::RecomputeHandle recompute(*document, id);
        return recompute.wait(tests::scaledTimeout(5s));
    });
    ASSERT_EQ(observed.wait_for(tests::scaledTimeout(2s)), std::future_status::ready);
    EXPECT_FALSE(observed.get().terminal());
    EXPECT_FALSE(command.status().terminal());

    _blocking->release();
    ASSERT_TRUE(waitForTerminal(command, tests::scaledTimeout(5s)));
}

TEST_F(DocumentExecutionLaneTest, ActiveRecomputeWaitInPreBindingWindowReportsRunning)
{
    auto* lane = doc()->executionLane();
    ASSERT_NE(lane, nullptr);
    auto* blocker = dynamic_cast<App::FeatureTestAsyncBlocker*>(
        doc()->addObject("App::FeatureTestAsyncBlocker", "PreBindingBlocker")
    );
    ASSERT_NE(blocker, nullptr);
    App::FeatureTestAsyncBlocker::resetBlocker();
    struct ReleaseBlocker
    {
        ~ReleaseBlocker()
        {
            App::FeatureTestAsyncBlocker::releaseBlocker();
        }
    } releaseBlocker;
    blocker->touch();

    App::DocumentRecomputeSnapshot observed;
    App::DocumentRecomputeId admittedId {0};
    bool coordinatorBoundBeforeWait = true;
    std::chrono::steady_clock::duration waitDuration {};

    // The dispatch runs before executeActiveRecompute submits the admitted
    // command, so the direct handle wait below starts before coordinator
    // binding.
    auto command = lane->dispatchToOwner([&] {
        auto execution = doc()->executionHandle();
        auto recomputeCommand = makeRecomputeCommand("prebinding-wait");
        recomputeCommand.recompute->featureIds = {"PreBindingBlocker"};
        const auto outcome = execution.trySubmit(std::move(recomputeCommand));
        if (outcome.result != App::DocumentCommandSubmitResult::Accepted) {
            throw std::runtime_error("blocking recompute was not admitted: " + outcome.diagnostic);
        }
        App::DocumentCommandHandle admitted(outcome.commandId, execution.identity());
        const auto admission = admitted.status();
        if (!admission.recompute || admission.recompute->id == 0) {
            throw std::runtime_error("blocking recompute has no admission id");
        }
        admittedId = static_cast<App::DocumentRecomputeId>(admission.recompute->id);
        coordinatorBoundBeforeWait = doc()->recomputeCoordinator().status(admittedId).has_value();
        App::RecomputeHandle recompute(*doc(), admittedId);
        const auto started = std::chrono::steady_clock::now();
        observed = recompute.wait(tests::scaledTimeout(5s));
        waitDuration = std::chrono::steady_clock::now() - started;
        return admitted;
    });

    EXPECT_FALSE(coordinatorBoundBeforeWait);
    EXPECT_EQ(observed.id, admittedId);
    EXPECT_EQ(observed.state, App::DocumentRecomputeState::Running) << observed.diagnostic;
    EXPECT_EQ(observed.diagnostic, "admitted; awaiting owner-thread coordinator submit");
    EXPECT_LT(waitDuration, tests::scaledTimeout(2s));

    // Binding and the controlled recompute execution can only begin after the
    // owner returned from the pre-binding wait.
    ASSERT_TRUE(App::FeatureTestAsyncBlocker::waitUntilStarted(tests::scaledTimeout(5s)));
    const auto bound = doc()->recomputeCoordinator().status(admittedId);
    ASSERT_TRUE(bound.has_value());
    EXPECT_FALSE(bound->terminal());
    EXPECT_FALSE(command.status().terminal());

    App::FeatureTestAsyncBlocker::releaseBlocker();
    ASSERT_TRUE(waitForTerminal(command, tests::scaledTimeout(5s)));
    const auto completed = command.status();
    EXPECT_EQ(completed.state, App::DocumentCommandState::Completed) << completed.diagnostic;

    App::RecomputeHandle recompute(*doc(), admittedId);
    const auto terminal = recompute.wait(0ms);
    EXPECT_EQ(terminal.id, admittedId);
    EXPECT_EQ(terminal.state, App::DocumentRecomputeState::Completed) << terminal.diagnostic;
}

TEST_F(DocumentExecutionLaneTest, RecomputeHandleWaitInPreBindingWindowDoesNotBlockNonOwnerPublisher)
{
    auto* lane = doc()->executionLane();
    ASSERT_NE(lane, nullptr);
    auto* blocker = dynamic_cast<App::FeatureTestAsyncBlocker*>(
        doc()->addObject("App::FeatureTestAsyncBlocker", "PreBindingNonOwnerBlocker")
    );
    ASSERT_NE(blocker, nullptr);
    App::FeatureTestAsyncBlocker::resetBlocker();
    struct ReleaseBlocker
    {
        ~ReleaseBlocker()
        {
            App::FeatureTestAsyncBlocker::releaseBlocker();
        }
    } releaseBlocker;
    blocker->touch();

    struct SubmissionHold
    {
        std::mutex mutex;
        std::condition_variable changed;
        bool holding {false};
        bool release {false};
        bool timedOut {false};
    };

    auto hold = std::make_shared<SubmissionHold>();
    struct ReleaseOnExit
    {
        std::shared_ptr<SubmissionHold> state;
        ~ReleaseOnExit()
        {
            std::lock_guard<std::mutex> lock(state->mutex);
            state->release = true;
            state->changed.notify_all();
        }
    } releaseOnExit {hold};

    std::future<void> ownerHeld;
    ASSERT_NO_THROW(ownerHeld = lane->postToOwner([state = hold] {
        std::unique_lock<std::mutex> lock(state->mutex);
        state->holding = true;
        state->changed.notify_all();
        if (!state->changed.wait_for(lock, tests::scaledTimeout(5s), [&] { return state->release; })) {
            state->timedOut = true;
            state->changed.notify_all();
        }
    }));
    {
        std::unique_lock<std::mutex> lock(hold->mutex);
        ASSERT_TRUE(hold->changed.wait_for(lock, tests::scaledTimeout(5s), [&] {
            return hold->holding;
        }));
    }

    auto execution = doc()->executionHandle();
    auto recomputeCommand = makeRecomputeCommand("prebinding-non-owner-wait");
    recomputeCommand.recompute->featureIds = {"PreBindingNonOwnerBlocker"};
    const auto outcome = execution.trySubmit(std::move(recomputeCommand));
    ASSERT_EQ(outcome.result, App::DocumentCommandSubmitResult::Accepted);
    App::DocumentCommandHandle command(outcome.commandId, execution.identity());
    const auto admission = command.status();
    ASSERT_TRUE(admission.recompute);
    ASSERT_NE(admission.recompute->id, 0U);
    const auto admittedId = static_cast<App::DocumentRecomputeId>(admission.recompute->id);

    bool ownerTimedOut = false;
    bool coordinatorBoundBeforeWait = true;
    {
        std::unique_lock<std::mutex> lock(hold->mutex);
        ownerTimedOut = hold->timedOut;
        if (!ownerTimedOut) {
            coordinatorBoundBeforeWait = doc()->recomputeCoordinator().status(admittedId).has_value();
        }
    }
    if (ownerTimedOut) {
        App::FeatureTestAsyncBlocker::releaseBlocker();
        ASSERT_TRUE(waitForTerminal(command, tests::scaledTimeout(5s)));
        ASSERT_FALSE(ownerTimedOut) << "owner released before the pre-binding wait";
    }
    EXPECT_FALSE(coordinatorBoundBeforeWait);

    struct WaiterState
    {
        std::mutex mutex;
        std::condition_variable changed;
        bool entered {false};
        bool returned {false};
        App::DocumentRecomputeSnapshot snapshot;
    };
    auto waiterState = std::make_shared<WaiterState>();
    std::jthread waiter([document = doc(), admittedId, waiterState] {
        {
            std::lock_guard<std::mutex> lock(waiterState->mutex);
            waiterState->entered = true;
        }
        waiterState->changed.notify_all();
        auto snapshot = App::RecomputeHandle(*document, admittedId).wait(tests::scaledTimeout(5s));
        {
            std::lock_guard<std::mutex> lock(waiterState->mutex);
            waiterState->snapshot = snapshot;
            waiterState->returned = true;
        }
        waiterState->changed.notify_all();
    });
    {
        std::unique_lock<std::mutex> lock(waiterState->mutex);
        ASSERT_TRUE(waiterState->changed.wait_for(lock, tests::scaledTimeout(5s), [&] {
            return waiterState->entered;
        }));
    }

    // No public API exposes a pending-waiter counter: hasPendingWork() counts
    // coordinator scheduler work, not waiting callers. Give the started worker
    // a short scheduling opportunity before releasing the owner. This is not
    // deterministic proof that wait() has entered; the assertions below still
    // require that it has not returned while publication progresses.
    std::this_thread::sleep_for(tests::scaledTimeout(50ms));

    bool ownerTimedOutBeforeRelease = false;
    {
        std::lock_guard<std::mutex> lock(hold->mutex);
        ownerTimedOutBeforeRelease = hold->timedOut;
        if (!ownerTimedOutBeforeRelease) {
            hold->release = true;
        }
    }
    hold->changed.notify_all();
    if (ownerTimedOutBeforeRelease) {
        App::FeatureTestAsyncBlocker::releaseBlocker();
        {
            std::unique_lock<std::mutex> lock(waiterState->mutex);
            static_cast<void>(waiterState->changed.wait_for(lock, tests::scaledTimeout(5s), [&] {
                return waiterState->returned;
            }));
        }
        ASSERT_TRUE(waitForTerminal(command, tests::scaledTimeout(5s)));
        ASSERT_FALSE(ownerTimedOutBeforeRelease)
            << "owner released before the non-owner wait became pending";
    }
    ASSERT_EQ(ownerHeld.wait_for(tests::scaledTimeout(5s)), std::future_status::ready);

    // The owner is now free to bind the coordinator and start the controlled
    // preparation. The non-owner wait must remain pending while that happens.
    ASSERT_TRUE(App::FeatureTestAsyncBlocker::waitUntilStarted(tests::scaledTimeout(5s)));
    EXPECT_TRUE(doc()->recomputeCoordinator().status(admittedId).has_value());
    bool waiterReturnedEarly = false;
    {
        std::lock_guard<std::mutex> lock(waiterState->mutex);
        waiterReturnedEarly = waiterState->returned;
    }
    EXPECT_FALSE(waiterReturnedEarly)
        << "non-owner wait returned before the publisher completed preparation";
    EXPECT_FALSE(command.status().terminal());

    App::FeatureTestAsyncBlocker::releaseBlocker();
    ASSERT_TRUE(waitForTerminal(command, tests::scaledTimeout(5s)));
    {
        std::unique_lock<std::mutex> lock(waiterState->mutex);
        ASSERT_TRUE(waiterState->changed.wait_for(lock, tests::scaledTimeout(5s), [&] {
            return waiterState->returned;
        }));
        const auto snapshot = waiterState->snapshot;
        EXPECT_EQ(snapshot.id, admittedId);
        EXPECT_EQ(snapshot.state, App::DocumentRecomputeState::Completed) << snapshot.diagnostic;
    }
    waiter.join();
    const auto completed = command.status();
    EXPECT_EQ(completed.state, App::DocumentCommandState::Completed) << completed.diagnostic;
}

TEST_F(DocumentExecutionLaneTest, ActiveRecomputeWaitReleasesAndRestoresTheGil)
{
    auto [command, id] = startBlockedRecompute();
    App::RecomputeHandle recompute(*doc(), id);
    App::DocumentRecomputeSnapshot completed;
    std::jthread pythonWorker;
    {
        Base::PyGILStateLocker gil;
        // The worker can release the operation only after wait() drops our GIL.
        // Keep its join outside the GIL scope so a broken wait fails cleanly.
        pythonWorker = std::jthread([blocking = _blocking] {
            Base::PyGILStateLocker workerGil;
            blocking->release();
        });
        completed = recompute.wait(tests::scaledTimeout(5s));
        EXPECT_NE(PyGILState_Check(), 0);
    }
    pythonWorker.join();
    EXPECT_EQ(completed.id, id);
    EXPECT_EQ(completed.state, App::DocumentRecomputeState::Completed);
    ASSERT_TRUE(waitForTerminal(command, tests::scaledTimeout(5s)));
}

TEST_F(DocumentExecutionLaneTest, GuiActiveRecomputeWaitHonoursItsDeadline)
{
    auto [command, id] = startBlockedRecompute();
    {
        GuiCloseDispatcher dispatcher(true);
        App::RecomputeHandle recompute(*doc(), id);
        const auto started = std::chrono::steady_clock::now();
        EXPECT_FALSE(recompute.wait(20ms).terminal());
        EXPECT_GE(std::chrono::steady_clock::now() - started, 20ms);
        EXPECT_FALSE(command.status().terminal());
    }
    _blocking->release();
    ASSERT_TRUE(waitForTerminal(command, tests::scaledTimeout(5s)));
}

TEST_F(DocumentExecutionLaneTest, GuiActiveRecomputeWaitServicesMarshalledTasksUntilCompletion)
{
    auto [command, id] = startBlockedRecompute();
    GuiCloseDispatcher dispatcher(true);
    bool serviced = false;
    // Join after enqueueing, without waiting for the GUI callback. Only the
    // main thread touches serviced, through the dispatcher's service hook.
    std::jthread notifier([blocking = _blocking, &serviced] {
        App::MainThreadSignalConfig::invoke(
            [blocking, &serviced] {
                serviced = true;
                blocking->release();
            },
            false
        );
    });
    notifier.join();

    App::RecomputeHandle recompute(*doc(), id);
    const auto completed = recompute.wait(tests::scaledTimeout(5s));
    EXPECT_TRUE(serviced);
    EXPECT_EQ(completed.state, App::DocumentRecomputeState::Completed);

    // Drain queued notifications even if wait() regresses and times out.
    _blocking->release();
    const auto deadline = std::chrono::steady_clock::now() + tests::scaledTimeout(5s);
    while (!command.status().terminal() && std::chrono::steady_clock::now() < deadline) {
        static_cast<void>(dispatcher.runOne(2ms));
    }
    EXPECT_TRUE(command.status().terminal());
}

TEST_F(DocumentExecutionLaneTest, GuiActiveRecomputeWaitRefusesABlockingNotification)
{
    auto [command, id] = startBlockedRecompute();
    App::RecomputeHandle recompute(*doc(), id);
    {
        GuiCloseDispatcher dispatcher;
        App::MainThreadSignalConfig::BlockingInvokeScope notification;
        EXPECT_THROW(static_cast<void>(recompute.wait(1s)), App::DocumentWouldBlock);
        EXPECT_FALSE(command.status().terminal());
    }
    _blocking->release();
    ASSERT_TRUE(waitForTerminal(command, tests::scaledTimeout(5s)));
}

TEST_F(DocumentExecutionLaneTest, CommandRecomputeWaitRefusesAmbientPropertySetter)
{
    auto [command, id] = startBlockedRecompute();
    _blocking->release();
    ASSERT_TRUE(waitForTerminal(command, tests::scaledTimeout(5s)));
    App::RecomputeHandle recompute(*doc(), App::RecomputeCommandHandle(command, id));
    ASSERT_TRUE(recompute.status().terminal());

    // Like the async mutation wait, exercise the admission rule with a
    // settled result so even a missing guard cannot stall the test.
    {
        App::CollaborationPropertyMutationScope setter(*doc());
        ASSERT_TRUE(App::Internal::callerHasAmbientPropertySetter());
        EXPECT_THROW(static_cast<void>(recompute.wait(1ms)), App::DocumentWouldBlock);
        EXPECT_TRUE(recompute.wait(0ms).terminal());
    }
    EXPECT_TRUE(recompute.wait(1ms).terminal());
}

TEST_F(DocumentExecutionLaneTest, CancellationDuringFinalizationKeepsCommandBoundRecomputeNonterminal)
{
    auto [command, id] = startBlockedRecompute();
    auto observation = std::make_shared<std::promise<App::DocumentRecomputeSnapshot>>();
    auto observed = observation->get_future();
    ::fastsignals::scoped_connection connection = doc()->signalRecomputed.connect(
        [document = doc(),
         command,
         id,
         observation](const App::Document&, const std::vector<App::DocumentObject*>&) mutable {
            const auto published = command.status();
            EXPECT_FALSE(published.terminal());
            EXPECT_TRUE(published.recompute);
            if (published.recompute) {
                EXPECT_EQ(published.recompute->state, App::DocumentCommandRecomputeState::Completed);
            }
            // Coordinator work has finished, but presentation still owns the
            // lane. Cancellation must remain observable until this slot returns.
            EXPECT_TRUE(command.cancel("cancel during presentation"));
            App::RecomputeHandle coordinator(*document, id);
            EXPECT_EQ(coordinator.status().state, App::DocumentRecomputeState::Completed);
            App::RecomputeHandle recompute(*document, App::RecomputeCommandHandle(command, id));
            observation->set_value(recompute.wait(0ms));
        }
    );

    _blocking->release();
    ASSERT_TRUE(waitForTerminal(command, tests::scaledTimeout(5s)));
    ASSERT_EQ(observed.wait_for(0ms), std::future_status::ready);
    const auto duringFinalization = observed.get();
    EXPECT_EQ(duringFinalization.state, App::DocumentRecomputeState::Cancelling);
    EXPECT_FALSE(duringFinalization.terminal());
    // A cancellation after coordinator completion cannot change its result.
    App::RecomputeHandle recompute(*doc(), id);
    EXPECT_EQ(recompute.wait(0ms).state, App::DocumentRecomputeState::Completed);
}

TEST_F(DocumentExecutionLaneTest, StalledStatePersistsWithoutProgress)
{
    _blocking->reset();

    auto handle = doc()->executionHandle();
    const auto outcome = handle.trySubmit(makeLaneBlockingRecomputeCommand());
    ASSERT_EQ(outcome.result, App::DocumentCommandSubmitResult::Accepted);
    ASSERT_TRUE(_blocking->waitUntilStarted(5s));

    App::DocumentCommandHandle commandHandle(outcome.commandId, handle.identity());
    const auto stallDelay = std::chrono::milliseconds(
        App::DocumentExecutionWatchdogSnapshot::StallThresholdMilliseconds + 500);
    std::this_thread::sleep_for(stallDelay);

    const auto stalledSnapshot = commandHandle.status();
    EXPECT_EQ(stalledSnapshot.state, App::DocumentCommandState::Stalled);

    const auto observeDeadline = std::chrono::steady_clock::now() + 1s;
    while (std::chrono::steady_clock::now() < observeDeadline) {
        EXPECT_EQ(commandHandle.status().state, App::DocumentCommandState::Stalled);
        std::this_thread::sleep_for(100ms);
    }

    _blocking->release();
}

TEST_F(DocumentExecutionLaneTest, RecomputePassesOptionsToAsync)
{
    auto* objectA = dynamic_cast<App::FeatureTest*>(
        doc()->addObject("App::FeatureTest", "OptionsCycleA"));
    auto* objectB = dynamic_cast<App::FeatureTest*>(
        doc()->addObject("App::FeatureTest", "OptionsCycleB"));
    ASSERT_NE(objectA, nullptr);
    ASSERT_NE(objectB, nullptr);
    objectA->Link.setValue(objectB);
    objectB->Link.setValue(objectA);
    objectA->touch();
    objectB->touch();

    auto handle = doc()->executionHandle();
    const auto outcome = handle.trySubmit(
        makeRecomputeCommand("force;options=4;", App::Document::DepNoCycle));
    ASSERT_EQ(outcome.result, App::DocumentCommandSubmitResult::Accepted);

    App::DocumentCommandHandle commandHandle(outcome.commandId, handle.identity());
    ASSERT_TRUE(waitForTerminal(commandHandle));
    EXPECT_EQ(commandHandle.status().state, App::DocumentCommandState::Failed);
}

TEST_F(DocumentExecutionLaneTest, CloseDocumentReturnsFalseWhileBusy)
{
    _blocking->reset();
    auto handle = doc()->executionHandle();
    const auto outcome = handle.trySubmit(makeLaneBlockingRecomputeCommand());
    ASSERT_EQ(outcome.result, App::DocumentCommandSubmitResult::Accepted);
    ASSERT_TRUE(_blocking->waitUntilStarted());

    EXPECT_FALSE(App::GetApplication().closeDocument(_docName.c_str()));

    App::DocumentCommandHandle commandHandle(outcome.commandId, handle.identity());
    EXPECT_TRUE(commandHandle.cancel("allow teardown"));
    _blocking->release();
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (!doc()->executionLane()->isIdle()
           && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(5ms);
    }
    ASSERT_TRUE(doc()->executionLane()->isIdle());
}

// ---------------------------------------------------------------------------
// New tests for PR-62 fixes
// ---------------------------------------------------------------------------

// H1: Stalled lane rejects admission immediately (no wait).
TEST_F(DocumentExecutionLaneTest, AdmissionRejectedImmediatelyWhenStalled)
{
    _blocking->reset();

    auto handle = doc()->executionHandle();
    const auto outcome = handle.trySubmit(makeLaneBlockingRecomputeCommand());
    ASSERT_EQ(outcome.result, App::DocumentCommandSubmitResult::Accepted);
    ASSERT_TRUE(_blocking->waitUntilStarted(5s));

    // Wait until watchdog declares Stalled.
    const auto stallDelay = std::chrono::milliseconds(
        App::DocumentExecutionWatchdogSnapshot::StallThresholdMilliseconds + 1000);
    std::this_thread::sleep_for(stallDelay);

    // Off-GUI-thread: trySubmit should return Busy, not block.
    const auto busyOutcome = handle.trySubmit(makeRecomputeCommand("stall-admission"));
    EXPECT_EQ(busyOutcome.result, App::DocumentCommandSubmitResult::Busy);

    _blocking->release();
}

// H1: Admission succeeds without timeout when the lane becomes free quickly.
TEST_F(DocumentExecutionLaneTest, AdmissionSucceedsBeforeTimeout)
{
    auto* feature = dynamic_cast<App::FeatureTest*>(
        doc()->addObject("App::FeatureTest", "AdmissionObj"));
    ASSERT_NE(feature, nullptr);
    feature->touch();

    auto handle = doc()->executionHandle();
    // Submit a fast recompute that completes quickly.
    const auto outcome = handle.trySubmit(makeRecomputeCommand("admission-fast"));
    ASSERT_EQ(outcome.result, App::DocumentCommandSubmitResult::Accepted);

    App::DocumentCommandHandle commandHandle(outcome.commandId, handle.identity());
    ASSERT_TRUE(waitForTerminal(commandHandle, 5s));
    EXPECT_TRUE(commandHandle.status().terminal());
}

// H5/M3: First status() of an admitted Recompute is not terminal Cancelled.
TEST_F(DocumentExecutionLaneTest, AdmittedRecomputeStatusIsNotTerminalOnFirstCheck)
{
    _blocking->reset();

    auto handle = doc()->executionHandle();
    const auto outcome = handle.trySubmit(makeLaneBlockingRecomputeCommand());
    ASSERT_EQ(outcome.result, App::DocumentCommandSubmitResult::Accepted);

    // The command snapshot must have a recompute id (set at trySubmit).
    App::DocumentCommandHandle commandHandle(outcome.commandId, handle.identity());
    const auto snap = commandHandle.status();
    ASSERT_TRUE(snap.recompute) << "Recompute snapshot must be set at admission";
    EXPECT_NE(snap.recompute->id, 0U) << "Admission id must be non-zero";
    // State must NOT be terminal (Cancelled/Completed/Failed).
    EXPECT_FALSE(snap.terminal()) << "Admitted command must not be terminal immediately";
    EXPECT_EQ(snap.state, App::DocumentCommandState::Running);

    _blocking->release();
}

// M9: After a successful Close, the handle still reports Completed/Close.
TEST_F(DocumentExecutionLaneTest, CloseHandleStaysCompletedAfterLaneGone)
{
    // Create a separate document so TearDown doesn't double-close.
    const std::string docName =
        App::GetApplication().getUniqueDocumentName("lane-close-m9");
    auto* closeDoc = App::GetApplication().newDocument(docName.c_str(), "testUser");
    ASSERT_NE(closeDoc, nullptr);

    auto handle = closeDoc->executionHandle();
    App::DocumentCommand closeCmd;
    closeCmd.kind = App::DocumentCommandKind::Close;
    closeCmd.document = handle.identity();
    const auto outcome = handle.trySubmit(std::move(closeCmd));
    ASSERT_EQ(outcome.result, App::DocumentCommandSubmitResult::Accepted);

    App::DocumentCommandHandle commandHandle(outcome.commandId, handle.identity());
    ASSERT_TRUE(waitForTerminal(commandHandle, 5s));

    // After lane teardown the handle must still return Completed/Close.
    const auto terminal = commandHandle.status();
    EXPECT_EQ(terminal.state, App::DocumentCommandState::Completed)
        << "Close handle must stay Completed after lane gone, got: "
        << terminal.diagnostic;
    EXPECT_EQ(terminal.kind, App::DocumentCommandKind::Close);
}

TEST_F(DocumentExecutionLaneTest, AcceptedCloseHonorsVetoChangedBeforeOwnerDispatchAndCanRetry)
{
    auto* originalDocument = doc();
    auto handle = originalDocument->executionHandle();
    GuiCloseDispatcher dispatcher;
    int admissions = 0;
    int lifecycleAdmissions = 0;
    const fastsignals::scoped_connection admission =
        App::GetApplication().signalBeforeCloseDocumentAdmission.connect(
            [&](App::Document& document) { if (&document == originalDocument) { ++admissions; } });
    const fastsignals::scoped_connection lifecycleAdmission =
        App::GetApplication().signalBeforeCloseDocumentLifecycleAdmission.connect(
            [&](App::Document& document) { if (&document == originalDocument) { ++lifecycleAdmissions; } });
    App::DocumentCommandSubmitOutcome outcome;
    originalDocument->executionLane()->dispatchToOwner([&] {
        auto command = makeKindCommand(App::DocumentCommandKind::Close);
        command.notifyBeforeClose = true;
        outcome = handle.trySubmit(std::move(command));
        originalDocument->setClosable(false);
    });
    ASSERT_EQ(outcome.result, App::DocumentCommandSubmitResult::Accepted) << outcome.diagnostic;
    App::DocumentCommandHandle first(outcome.commandId, handle.identity());
    ASSERT_TRUE(dispatcher.runOne(tests::scaledTimeout(5s)));
    ASSERT_TRUE(waitForTerminal(first));
    EXPECT_EQ(admissions, 0);
    EXPECT_EQ(lifecycleAdmissions, 0);
    const auto rejected = first.status();
    auto* liveDocument = App::GetApplication().getDocument(_docName.c_str());
    if (liveDocument != originalDocument) {
        _doc = nullptr;
    }
    ASSERT_EQ(liveDocument, originalDocument);
    EXPECT_EQ(rejected.kind, App::DocumentCommandKind::Close);
    EXPECT_EQ(rejected.state, App::DocumentCommandState::Failed) << rejected.diagnostic;

    liveDocument->setClosable(true);
    const auto retry = handle.trySubmit(makeKindCommand(App::DocumentCommandKind::Close));
    ASSERT_EQ(retry.result, App::DocumentCommandSubmitResult::Accepted) << retry.diagnostic;
    App::DocumentCommandHandle second(retry.commandId, handle.identity());
    ASSERT_TRUE(dispatcher.runOne(tests::scaledTimeout(5s)));
    ASSERT_TRUE(waitForTerminal(second));
    EXPECT_EQ(lifecycleAdmissions, 1);
    auto* afterRetry = App::GetApplication().getDocument(_docName.c_str());
    if (!afterRetry) {
        _doc = nullptr;
    }
    EXPECT_EQ(second.status().state, App::DocumentCommandState::Completed);
    EXPECT_EQ(first.status().state, App::DocumentCommandState::Failed);
    EXPECT_EQ(afterRetry, nullptr);
}

// M5: Work admitted before shutdown completes while the document stays alive.
TEST(DocumentExecutionLaneShutdownDeathTest, ShutdownDoesNotHang)
{
    // Re-exec rather than fork any existing application threads. Create the
    // document only in the child so a stuck shutdown cannot hang parent teardown.
    ::testing::GTEST_FLAG(death_test_style) = "threadsafe";
    ASSERT_EXIT(
        ([] {
            tests::initApplication();
            std::promise<void> watchdog;
            std::thread([done = watchdog.get_future()] {
                if (done.wait_for(tests::scaledTimeout(3s)) != std::future_status::ready) {
                    std::fputs("owner thread did not exit within the shutdown deadline\n", stderr);
                    std::_Exit(2);
                }
            }).detach();

            const auto checkShutdown = [](const std::string& reason) {
                const auto name = App::GetApplication().getUniqueDocumentName("lane-shutdown");
                auto* document = App::GetApplication().newDocument(name.c_str(), "testUser");
                ASSERT_NE(document, nullptr);
                auto* lane = document->executionLane();
                ASSERT_NE(lane, nullptr);

                auto entered = std::make_shared<std::promise<void>>();
                auto ownerEntered = entered->get_future();
                std::promise<void> releaseOwner;
                bool released = false;
                Base::ScopeGuard releaseOnFailure([&] {
                    if (!released) {
                        releaseOwner.set_value();
                    }
                });
                auto blocker = lane->postToOwner(
                    [entered, release = releaseOwner.get_future()] {
                        entered->set_value();
                        release.wait();
                    });
                ASSERT_EQ(ownerEntered.wait_for(tests::scaledTimeout(3s)), std::future_status::ready);

                auto counter = std::make_shared<std::atomic<int>>(0);
                std::array<std::future<int>, 4> queued;
                for (int i = 0; i < 4; ++i) {
                    queued[i] = lane->postToOwner([counter, i] {
                        counter->fetch_add(1, std::memory_order_relaxed);
                        if (i == 2) {
                            throw std::runtime_error("queued dispatch failure");
                        }
                        return i;
                    });
                }
                EXPECT_EQ(blocker.wait_for(0s), std::future_status::timeout);
                for (auto& future : queued) {
                    EXPECT_EQ(future.wait_for(0s), std::future_status::timeout);
                }

                auto execution = document->executionHandle();
                App::DocumentCommand request;
                request.kind = App::DocumentCommandKind::Recompute;
                request.document = execution.identity();
                request.recompute.emplace();
                const auto outcome = execution.trySubmit(std::move(request));
                ASSERT_TRUE(outcome.accepted()) << outcome.diagnostic;
                App::DocumentCommandHandle command(outcome.commandId, execution.identity());
                const auto admitted = command.status();
                ASSERT_TRUE(admitted.recompute);
                const auto recomputeId = admitted.recompute->id;

                lane->requestShutdown(reason);
                for (auto& future : queued) {
                    EXPECT_EQ(future.wait_for(0s), std::future_status::timeout);
                }
                EXPECT_THROW(
                    static_cast<void>(lane->postToOwner([counter] {
                        counter->fetch_add(100, std::memory_order_relaxed);
                    })),
                    App::DocumentWouldBlock);

                releaseOwner.set_value();
                released = true;
                // Returning from join proves actual thread exit. The child
                // watchdog bounds this wait, including a broken shutdown loop.
                lane->joinThread();
                EXPECT_EQ(command.status().state, App::DocumentCommandState::Cancelled);
                EXPECT_EQ(command.status().diagnostic,
                          reason.empty() ? "document closing" : reason);
                EXPECT_FALSE(document->recomputeCoordinator().status(recomputeId));

                const auto blockerStatus = blocker.wait_for(0s);
                EXPECT_EQ(blockerStatus, std::future_status::ready);
                if (blockerStatus == std::future_status::ready) {
                    EXPECT_NO_THROW(blocker.get());
                }
                for (int i = 0; i < 4; ++i) {
                    SCOPED_TRACE(i);
                    const auto status = queued[i].wait_for(0s);
                    EXPECT_EQ(status, std::future_status::ready);
                    if (status != std::future_status::ready) {
                        continue;
                    }
                    if (i == 2) {
                        EXPECT_THROW(queued[i].get(), std::runtime_error);
                    }
                    else {
                        int value = -1;
                        EXPECT_NO_THROW(value = queued[i].get());
                        EXPECT_EQ(value, i);
                    }
                }
                EXPECT_EQ(counter->load(std::memory_order_relaxed), 4);
            };
            checkShutdown("test shutdown with outstanding dispatches");
            checkShutdown("");
            // Fatal assertions return from checkShutdown after releasing the
            // owner. Never enter child fixture teardown on a failing path.
            std::_Exit(::testing::Test::HasFailure() ? 1 : 0);
        }()),
        ::testing::ExitedWithCode(0),
        "");
}

std::string dumpIntegerProperty(const long value)
{
    App::PropertyInteger property;
    property.setValue(value);
    std::ostringstream stream(std::ios::binary);
    property.dumpToStream(stream, 1);
    return stream.str();
}

App::DocumentCommandPropertyValue integerEdit(App::Document& document,
                                              App::DocumentObject& object,
                                              const long value)
{
    App::DocumentCommandPropertyValue propertyValue;
    propertyValue.stableObjectIdentity = document.collaborationObjectIdentity(object);
    propertyValue.propertyName = "Integer";
    propertyValue.copiedValue = dumpIntegerProperty(value);
    return propertyValue;
}

App::DocumentCommand fencedIntegerEdit(App::Document& document,
                                         App::DocumentObject& object,
                                         const long value,
                                         std::vector<App::DocumentRevisionObservation> expected)
{
    App::DocumentCommand command;
    command.kind = App::DocumentCommandKind::Edit;
    command.document = document.executionHandle().identity();
    command.expectedRevisions = std::move(expected);
    command.edit = App::DocumentCommandEditPayload {};
    command.edit->operationId = "fenced-integer-edit";
    command.edit->propertyValues.push_back(integerEdit(document, object, value));
    return command;
}

TEST_F(DocumentExecutionLaneTest, FencedRecomputeCommitsWithMatchingCommandFence)
{
    auto* feature = dynamic_cast<App::FeatureTest*>(
        doc()->addObject("App::FeatureTest", "FencedMatchingNode"));
    ASSERT_NE(feature, nullptr);
    feature->Integer.setValue(1);
    const auto integerKey =
        App::DocumentRevisionKey::objectProperty("FencedMatchingNode", "Integer");
    const auto modelKey =
        App::DocumentRevisionKey::objectModel("FencedMatchingNode");
    const auto structureKey = App::DocumentRevisionKey::documentStructure();
    auto command = makeRecomputeCommand("fenced-matching-recompute");
    command.recompute->featureIds = {"FencedMatchingNode"};
    command.recompute->force = true;
    command.expectedRevisions =
        doc()->collaborationRevisions().capture({integerKey, modelKey, structureKey});
    const auto expectedExecutions = feature->ExecCount.getValue();

    auto handle = doc()->executionHandle();
    const auto outcome = handle.trySubmit(std::move(command));
    ASSERT_EQ(outcome.result, App::DocumentCommandSubmitResult::Accepted)
        << outcome.diagnostic;
    App::DocumentCommandHandle commandHandle(outcome.commandId, handle.identity());
    ASSERT_TRUE(waitForTerminal(commandHandle, tests::scaledTimeout(30s)));
    const auto snapshot = commandHandle.status();
    EXPECT_EQ(snapshot.state, App::DocumentCommandState::Completed) << snapshot.diagnostic;
    EXPECT_EQ(feature->Integer.getValue(), 1);
    EXPECT_EQ(feature->ExecCount.getValue(), expectedExecutions + 1);
}

TEST_F(DocumentExecutionLaneTest, ExpectedRevisionFenceAcceptsMatchingAndRejectsStaleKeys)
{
    auto* feature = dynamic_cast<App::FeatureTest*>(
        doc()->addObject("App::FeatureTest", "FencedObject"));
    ASSERT_NE(feature, nullptr);
    feature->Integer.setValue(1);
    auto handle = doc()->executionHandle();

    const std::array<App::DocumentRevisionKey, 6> keys {
        App::DocumentRevisionKey::objectExistence("FencedObject"),
        App::DocumentRevisionKey::objectModel("FencedObject"),
        App::DocumentRevisionKey::objectStructure("FencedObject"),
        App::DocumentRevisionKey::documentStructure(),
        App::DocumentRevisionKey::unknownModelMutation(),
        App::DocumentRevisionKey::objectProperty("FencedObject", "Integer"),
    };

    long expectedValue = 1;
    for (const auto& key : keys) {
        const auto current = doc()->collaborationRevisions().current(key);
        auto matching = fencedIntegerEdit(*doc(), *feature, ++expectedValue, {{key, current}});
        const auto accepted = handle.trySubmit(std::move(matching));
        ASSERT_TRUE(accepted.accepted()) << accepted.diagnostic;
        App::DocumentCommandHandle command(accepted.commandId, handle.identity());
        ASSERT_TRUE(waitForTerminal(command));
        ASSERT_EQ(command.status().state, App::DocumentCommandState::Completed)
            << command.status().diagnostic;
        ASSERT_EQ(feature->Integer.getValue(), expectedValue);

        const auto staleRevision = doc()->collaborationRevisions().current(key);
        auto stale = fencedIntegerEdit(
            *doc(), *feature, expectedValue + 100, {{key, staleRevision + 1}});
        const auto rejected = handle.trySubmit(std::move(stale));
        ASSERT_EQ(rejected.result, App::DocumentCommandSubmitResult::Conflict)
            << rejected.diagnostic;
        EXPECT_EQ(rejected.commandId, 0U);
        EXPECT_NE(rejected.diagnostic.find("stale"), std::string::npos)
            << rejected.diagnostic;
        EXPECT_EQ(feature->Integer.getValue(), expectedValue);
    }

    std::vector<App::DocumentRevisionObservation> multiStale;
    for (const auto& key : keys) {
        multiStale.emplace_back(
            key, doc()->collaborationRevisions().current(key) + 1);
    }
    const auto rejected =
        handle.trySubmit(fencedIntegerEdit(*doc(), *feature, 999, std::move(multiStale)));
    EXPECT_EQ(rejected.result, App::DocumentCommandSubmitResult::Conflict)
        << rejected.diagnostic;
    EXPECT_NE(rejected.diagnostic.find("stale"), std::string::npos);
    EXPECT_EQ(feature->Integer.getValue(), expectedValue);
}

TEST_F(DocumentExecutionLaneTest, ExpectedRevisionFenceRejectsMalformedObservations)
{
    auto* feature = dynamic_cast<App::FeatureTest*>(
        doc()->addObject("App::FeatureTest", "FencedMalformed"));
    ASSERT_NE(feature, nullptr);
    feature->Integer.setValue(1);
    auto handle = doc()->executionHandle();

    auto invalid = fencedIntegerEdit(
        *doc(),
        *feature,
        2,
        {{App::DocumentRevisionKey::objectProperty("FencedMalformed", ""), 1}});
    const auto invalidOutcome = handle.trySubmit(std::move(invalid));
    EXPECT_EQ(invalidOutcome.result, App::DocumentCommandSubmitResult::Unsupported);
    EXPECT_EQ(invalidOutcome.commandId, 0U);
    EXPECT_NE(invalidOutcome.diagnostic.find("invalid key"), std::string::npos)
        << invalidOutcome.diagnostic;

    const auto key = App::DocumentRevisionKey::documentStructure();
    const auto revision = doc()->collaborationRevisions().current(key);
    auto duplicate = fencedIntegerEdit(*doc(), *feature, 2, {{key, revision}, {key, revision}});
    const auto duplicateOutcome = handle.trySubmit(std::move(duplicate));
    EXPECT_EQ(duplicateOutcome.result, App::DocumentCommandSubmitResult::Unsupported);
    EXPECT_EQ(duplicateOutcome.commandId, 0U);
    EXPECT_NE(duplicateOutcome.diagnostic.find("duplicate"), std::string::npos)
        << duplicateOutcome.diagnostic;
    EXPECT_EQ(feature->Integer.getValue(), 1);
}

TEST_F(DocumentExecutionLaneTest, ActivePropertySetterRejectsFencedEditBeforeEffects)
{
    auto* feature = dynamic_cast<App::FeatureTest*>(
        doc()->addObject("App::FeatureTest", "WriterFencedEdit"));
    ASSERT_NE(feature, nullptr);
    feature->Integer.setValue(1);
    const auto key = App::DocumentRevisionKey::objectProperty("WriterFencedEdit", "Integer");
    auto handle = doc()->executionHandle();

    std::mutex mutex;
    std::condition_variable changed;
    bool entered = false;
    bool release = false;
    std::atomic<bool> paused {false};
    std::atomic<bool> nestedFinished {false};
    fastsignals::scoped_connection connection = feature->signalBeforeChange.connect(
        [&](const App::DocumentObject&, const App::Property& property) {
            if (&property != &feature->Integer
                || paused.exchange(true, std::memory_order_acq_rel)) {
                return;
            }
            // The inner setter completes while the outer setter is still active.
            // Its completion must not release the outer writer span.
            feature->Integer.setValue(2);
            nestedFinished.store(true, std::memory_order_release);
            {
                std::lock_guard lock(mutex);
                entered = true;
            }
            changed.notify_all();
            std::unique_lock lock(mutex);
            changed.wait(lock, [&] { return release; });
        });
    std::thread setter([&] { feature->Integer.setValue(4); });
    bool terminal = false;
    bool observed = false;
    App::DocumentCommandSnapshot snapshot;
    App::DocumentCommandSubmitOutcome outcome;
    std::pair<App::DocumentCommandSubmitOutcome, App::DocumentCommandSnapshot> recomputeResult {
        App::DocumentCommandSubmitOutcome {},
        App::DocumentCommandSnapshot {}};
    {
        std::unique_lock lock(mutex);
        observed = changed.wait_for(lock, tests::scaledTimeout(5s), [&] { return entered; });
    }
    auto runWhilePaused = [&](App::DocumentCommand pending) {
        const auto result = handle.trySubmit(std::move(pending));
        if (!result.accepted()) {
            return std::pair {result, App::DocumentCommandSnapshot {}};
        }
        App::DocumentCommandHandle commandHandle(result.commandId, handle.identity());
        static_cast<void>(waitForTerminal(commandHandle, tests::scaledTimeout(10s)));
        return std::pair {result, commandHandle.status()};
    };
    auto recomputeCommand = makeRecomputeCommand("fenced-writer-recompute");
    recomputeCommand.recompute->featureIds = {"WriterFencedEdit"};
    recomputeCommand.recompute->force = true;
    recomputeCommand.expectedRevisions = doc()->collaborationRevisions().capture({key});
    if (observed) {
        auto command = fencedIntegerEdit(
            *doc(), *feature, 7, doc()->collaborationRevisions().capture({key}));
        outcome = handle.trySubmit(std::move(command));
        if (outcome.accepted()) {
            App::DocumentCommandHandle commandHandle(outcome.commandId, handle.identity());
            terminal = waitForTerminal(commandHandle, tests::scaledTimeout(10s));
            snapshot = commandHandle.status();
        }
        recomputeResult = runWhilePaused(std::move(recomputeCommand));
    }
    {
        std::lock_guard lock(mutex);
        release = true;
    }
    changed.notify_all();
    setter.join();

    ASSERT_TRUE(observed);
    EXPECT_TRUE(nestedFinished.load(std::memory_order_acquire));
    ASSERT_TRUE(outcome.accepted()) << outcome.diagnostic;
    ASSERT_TRUE(terminal);
    EXPECT_EQ(snapshot.state, App::DocumentCommandState::Failed) << snapshot.diagnostic;
    EXPECT_NE(snapshot.diagnostic.find("writer"), std::string::npos) << snapshot.diagnostic;
    EXPECT_EQ(feature->Integer.getValue(), 4);
    ASSERT_TRUE(recomputeResult.first.accepted()) << recomputeResult.first.diagnostic;
    EXPECT_EQ(recomputeResult.second.state, App::DocumentCommandState::Failed)
        << recomputeResult.second.diagnostic;
    EXPECT_NE(recomputeResult.second.diagnostic.find("writer"), std::string::npos);
    EXPECT_NE(doc(), nullptr);

    auto retry = fencedIntegerEdit(
        *doc(), *feature, 3, doc()->collaborationRevisions().capture({key}));
    const auto retryOutcome = handle.trySubmit(std::move(retry));
    ASSERT_TRUE(retryOutcome.accepted()) << retryOutcome.diagnostic;
    App::DocumentCommandHandle retryHandle(retryOutcome.commandId, handle.identity());
    ASSERT_TRUE(waitForTerminal(retryHandle, tests::scaledTimeout(10s)));
    EXPECT_EQ(retryHandle.status().state, App::DocumentCommandState::Completed)
        << retryHandle.status().diagnostic;
    EXPECT_EQ(feature->Integer.getValue(), 3);
}

TEST_F(DocumentExecutionLaneTest, CommandEffectRejectsForeignPropertyWriter)
{
    auto* feature = dynamic_cast<App::FeatureTest*>(
        doc()->addObject("App::FeatureTest", "CommandWriterGuard"));
    ASSERT_NE(feature, nullptr);
    feature->Integer.setValue(1);
    const auto key = App::DocumentRevisionKey::objectProperty("CommandWriterGuard", "Integer");
    auto command = fencedIntegerEdit(
        *doc(), *feature, 5, doc()->collaborationRevisions().capture({key}));
    std::atomic<bool> handled {false};
    std::atomic<bool> workerThrew {false};
    std::atomic<bool> workerFinished {false};
    fastsignals::scoped_connection connection = feature->signalBeforeChange.connect(
        [&](const App::DocumentObject&, const App::Property& property) {
            if (&property != &feature->Integer
                || handled.exchange(true, std::memory_order_acq_rel)) {
                return;
            }
            std::thread worker([&] {
                try {
                    feature->Integer.setValue(99);
                }
                catch (const Base::Exception&) {
                    workerThrew.store(true, std::memory_order_release);
                }
                catch (...) {
                    workerThrew.store(true, std::memory_order_release);
                }
                workerFinished.store(true, std::memory_order_release);
            });
            worker.join();
        });
    auto handle = doc()->executionHandle();
    const auto outcome = handle.trySubmit(std::move(command));
    ASSERT_TRUE(outcome.accepted()) << outcome.diagnostic;
    App::DocumentCommandHandle commandHandle(outcome.commandId, handle.identity());
    ASSERT_TRUE(waitForTerminal(commandHandle, tests::scaledTimeout(10s)));
    const auto snapshot = commandHandle.status();
    EXPECT_EQ(snapshot.state, App::DocumentCommandState::Completed) << snapshot.diagnostic;
    EXPECT_EQ(feature->Integer.getValue(), 5);
    EXPECT_TRUE(workerThrew.load(std::memory_order_acquire));
    EXPECT_TRUE(workerFinished.load(std::memory_order_acquire));
}

TEST_F(DocumentExecutionLaneTest, ThrowingPropertySetterReleasesWriterFence)
{
    auto* owner = dynamic_cast<App::FeatureTest*>(
        doc()->addObject("App::FeatureTest", "WriterThrowOwner"));
    auto* local = dynamic_cast<App::FeatureTest*>(
        doc()->addObject("App::FeatureTest", "WriterThrowTarget"));
    ASSERT_NE(owner, nullptr);
    ASSERT_NE(local, nullptr);
    owner->Integer.setValue(1);
    auto* link = dynamic_cast<App::PropertyXLink*>(
        owner->addDynamicProperty("App::PropertyXLink", "ExternalLink"));
    ASSERT_NE(link, nullptr);
    const auto foreignName =
        App::GetApplication().getUniqueDocumentName("WriterThrowForeign");
    auto* foreign = App::GetApplication().newDocument(foreignName.c_str());
    ASSERT_NE(foreign, nullptr);
    auto* foreignTarget = foreign->addObject("App::FeatureTest", "ForeignTarget");
    ASSERT_NE(foreignTarget, nullptr);
    EXPECT_THROW(link->setValue(foreignTarget), Base::RuntimeError);
    App::GetApplication().closeDocument(foreignName.c_str());
    {
        fastsignals::scoped_connection throwing = owner->signalBeforeChange.connect(
            [&](const App::DocumentObject&, const App::Property& property) {
                if (&property == &owner->Integer) {
                    throw Base::RuntimeError("throwing before-change observer");
                }
            });
        EXPECT_THROW(owner->Integer.setValue(3), Base::RuntimeError);
    }
    EXPECT_NO_THROW(owner->Integer.setValue(1));
    EXPECT_NO_THROW(link->setValue(local));
    const auto key = App::DocumentRevisionKey::objectProperty("WriterThrowOwner", "Integer");
    auto command = fencedIntegerEdit(
        *doc(), *owner, 5, doc()->collaborationRevisions().capture({key}));
    auto handle = doc()->executionHandle();
    const auto outcome = handle.trySubmit(std::move(command));
    ASSERT_TRUE(outcome.accepted()) << outcome.diagnostic;
    App::DocumentCommandHandle commandHandle(outcome.commandId, handle.identity());
    ASSERT_TRUE(waitForTerminal(commandHandle, tests::scaledTimeout(10s)));
    EXPECT_EQ(commandHandle.status().state, App::DocumentCommandState::Completed)
        << commandHandle.status().diagnostic;
    EXPECT_EQ(owner->Integer.getValue(), 5);
}

TEST_F(DocumentExecutionLaneTest, WriterExclusionMakesReadinessUnavailable)
{
    EXPECT_TRUE(doc()->getMutationReadiness().ready);
    EXPECT_TRUE(App::Internal::DocumentExecutionLaneTestAccess::
                    readinessReadyOnOwnerWhileWriterExclusionHeld(*doc()));
    const auto readiness =
        App::Internal::DocumentExecutionLaneTestAccess::readinessWhileWriterExclusionHeld(*doc());
    EXPECT_FALSE(readiness.ready);
    // The public readiness contract requires at least one reported blocker
    // whenever ready is false, including while an admitted command owns the writer.
    EXPECT_TRUE(readiness.pendingTransaction || readiness.bookedTransaction != 0
                || readiness.transactionLocked || readiness.recomputing
                || readiness.mustExecute || readiness.pendingRemoval || readiness.commitBarrier
                || readiness.notificationReplay || readiness.poisoned || readiness.quarantined);
    EXPECT_NE(readiness.diagnostic.find("admitted document command"), std::string::npos);
    EXPECT_TRUE(doc()->getMutationReadiness().ready);
}

TEST_F(DocumentExecutionLaneTest, DestroyedPropertyReleasesAllPendingWriterSpans)
{
    class PendingInteger final: public App::PropertyInteger
    {
    public:
        using App::Property::aboutToSetValue;
    };

    auto* feature = dynamic_cast<App::FeatureTest*>(
        doc()->addObject("App::FeatureTest", "DestroyedWriter"));
    ASSERT_NE(feature, nullptr);
    feature->Integer.setValue(1);
    {
        auto property = std::make_unique<PendingInteger>();
        property->setContainer(doc());
        // Legacy unguarded brackets may be interrupted by destruction.
        property->aboutToSetValue();
        property->aboutToSetValue();
        {
            EXPECT_FALSE(App::Internal::DocumentExecutionLaneTestAccess::
                             tryAcquireWriterExclusion(*doc()));
        }
        property.reset();
        {
            EXPECT_TRUE(App::Internal::DocumentExecutionLaneTestAccess::
                            tryAcquireWriterExclusion(*doc()));
        }
    }

    const auto key = App::DocumentRevisionKey::objectProperty("DestroyedWriter", "Integer");
    auto command = fencedIntegerEdit(
        *doc(), *feature, 5, doc()->collaborationRevisions().capture({key}));
    auto handle = doc()->executionHandle();
    const auto outcome = handle.trySubmit(std::move(command));
    ASSERT_TRUE(outcome.accepted()) << outcome.diagnostic;
    App::DocumentCommandHandle receipt(outcome.commandId, handle.identity());
    ASSERT_TRUE(waitForTerminal(receipt, tests::scaledTimeout(10s)));
    EXPECT_EQ(receipt.status().state, App::DocumentCommandState::Completed)
        << receipt.status().diagnostic;
    EXPECT_EQ(feature->Integer.getValue(), 5);
}

#if defined(FREECAD_DOCUMENTFILEWRITER_TEST_API)
TEST_F(DocumentExecutionLaneTest, FailedFenceReleasesWriterBeforeTerminalObservation)
{
    struct Gate
    {
        std::mutex mutex;
        std::condition_variable changed;
        std::thread::id owner;
        bool visible {false};
        bool release {false};
    };
    static std::mutex currentMutex;
    static std::shared_ptr<Gate> currentGate;
    auto* feature = dynamic_cast<App::FeatureTest*>(
        doc()->addObject("App::FeatureTest", "TerminalWriter"));
    ASSERT_NE(feature, nullptr);
    feature->Integer.setValue(1);
    const auto key = App::DocumentRevisionKey::objectProperty("TerminalWriter", "Integer");
    auto expected = doc()->collaborationRevisions().capture({key});
    auto command = fencedIntegerEdit(*doc(), *feature, 3, std::move(expected));
    auto handle = doc()->executionHandle();
    auto gate = std::make_shared<Gate>();
    gate->owner = doc()->executionLane()->ownerThreadId();
    {
        std::lock_guard lock(currentMutex);
        currentGate = gate;
    }
    Base::ScopeGuard cleanup([gate] {
        App::Internal::DocumentExecutionLaneTestAccess::setTerminalSnapshotVisibleHook(nullptr);
        {
            std::lock_guard lock(gate->mutex);
            gate->release = true;
        }
        gate->changed.notify_all();
        std::lock_guard lock(currentMutex);
        currentGate.reset();
    });
    App::Internal::DocumentExecutionLaneTestAccess::setTerminalSnapshotVisibleHook(+[] {
        std::shared_ptr<Gate> gate;
        {
            std::lock_guard lock(currentMutex);
            gate = currentGate;
        }
        if (!gate || std::this_thread::get_id() != gate->owner) {
            return;
        }
        std::unique_lock lock(gate->mutex);
        gate->visible = true;
        gate->changed.notify_all();
        gate->changed.wait(lock, [&] { return gate->release; });
    });
    App::DocumentCommandSubmitOutcome outcome;
    doc()->executionLane()->dispatchToOwner([&] {
        outcome = handle.trySubmit(std::move(command));
        feature->Integer.setValue(2); // Stale the admitted fence before execution.
    });
    ASSERT_TRUE(outcome.accepted()) << outcome.diagnostic;
    App::DocumentCommandHandle receipt(outcome.commandId, handle.identity());
    {
        std::unique_lock lock(gate->mutex);
        ASSERT_TRUE(gate->changed.wait_for(lock, tests::scaledTimeout(10s),
                                          [&] { return gate->visible; }));
    }
    ASSERT_TRUE(waitForTerminal(receipt, tests::scaledTimeout(10s)));
    EXPECT_EQ(receipt.status().state, App::DocumentCommandState::Failed);
    EXPECT_NE(receipt.status().diagnostic.find("stale"), std::string::npos);

    std::mutex writerMutex;
    std::condition_variable writerChanged;
    bool finished = false;
    bool succeeded = false;
    std::thread writer([&] {
        try {
            feature->Integer.setValue(9);
            succeeded = true;
        }
        catch (...) {}
        {
            std::lock_guard lock(writerMutex);
            finished = true;
        }
        writerChanged.notify_all();
    });
    bool finishedWhileTerminalVisible;
    {
        std::unique_lock lock(writerMutex);
        finishedWhileTerminalVisible = writerChanged.wait_for(
            lock, tests::scaledTimeout(5s), [&] { return finished; });
    }
    {
        std::lock_guard lock(gate->mutex);
        gate->release = true;
    }
    gate->changed.notify_all();
    writer.join();
    EXPECT_TRUE(finishedWhileTerminalVisible);
    EXPECT_TRUE(succeeded);
    EXPECT_EQ(feature->Integer.getValue(), 9);
}
#endif

TEST_F(DocumentExecutionLaneTest, QueuedMutationRejectsFencedEditBeforeEffects)
{
    auto* feature = dynamic_cast<App::FeatureTest*>(
        doc()->addObject("App::FeatureTest", "QueuedEdit"));
    ASSERT_NE(feature, nullptr);
    feature->Integer.setValue(1);
    const auto key = App::DocumentRevisionKey::objectProperty("QueuedEdit", "Integer");
    auto command = fencedIntegerEdit(
        *doc(),
        *feature,
        7,
        doc()->collaborationRevisions().capture({key}));
    auto handle = doc()->executionHandle();

    App::DocumentCommandSubmitOutcome outcome;
    doc()->executionLane()->dispatchToOwner([&] {
        outcome = handle.trySubmit(std::move(command));
        feature->Integer.setValue(2);
    });
    ASSERT_EQ(outcome.result, App::DocumentCommandSubmitResult::Accepted)
        << outcome.diagnostic;
    App::DocumentCommandHandle commandHandle(outcome.commandId, handle.identity());
    ASSERT_TRUE(waitForTerminal(commandHandle));
    const auto snapshot = commandHandle.status();
    EXPECT_EQ(snapshot.state, App::DocumentCommandState::Failed) << snapshot.diagnostic;
    EXPECT_NE(snapshot.diagnostic.find("stale"), std::string::npos) << snapshot.diagnostic;
    EXPECT_EQ(feature->Integer.getValue(), 2);
}

TEST_F(DocumentExecutionLaneTest, QueuedMutationRejectsFencedRecomputeBeforeSubmission)
{
    auto* feature = dynamic_cast<App::FeatureTest*>(
        doc()->addObject("App::FeatureTest", "QueuedRecompute"));
    ASSERT_NE(feature, nullptr);
    feature->Integer.setValue(1);
    const auto key = App::DocumentRevisionKey::objectProperty("QueuedRecompute", "Integer");
    auto command = makeRecomputeCommand("queued-stale-recompute");
    command.recompute->featureIds = {"QueuedRecompute"};
    command.expectedRevisions = doc()->collaborationRevisions().capture({key});
    auto handle = doc()->executionHandle();
    std::atomic<int> beforeRecompute {0};
    ::fastsignals::scoped_connection connection = doc()->signalBeforeRecompute.connect(
        [&](const App::Document&) { beforeRecompute.fetch_add(1, std::memory_order_relaxed); });

    App::DocumentCommandSubmitOutcome outcome;
    doc()->executionLane()->dispatchToOwner([&] {
        outcome = handle.trySubmit(std::move(command));
        feature->Integer.setValue(2);
    });
    ASSERT_EQ(outcome.result, App::DocumentCommandSubmitResult::Accepted)
        << outcome.diagnostic;
    App::DocumentCommandHandle commandHandle(outcome.commandId, handle.identity());
    ASSERT_TRUE(waitForTerminal(commandHandle));
    const auto snapshot = commandHandle.status();
    EXPECT_EQ(snapshot.state, App::DocumentCommandState::Failed) << snapshot.diagnostic;
    EXPECT_NE(snapshot.diagnostic.find("stale"), std::string::npos) << snapshot.diagnostic;
    EXPECT_EQ(beforeRecompute.load(std::memory_order_relaxed), 0);
    EXPECT_EQ(feature->Integer.getValue(), 2);
}

TEST_F(DocumentExecutionLaneTest, QueuedMutationRejectsFencedCloseBeforeClosingDocument)
{
    auto* feature = dynamic_cast<App::FeatureTest*>(
        doc()->addObject("App::FeatureTest", "QueuedClose"));
    ASSERT_NE(feature, nullptr);
    feature->Integer.setValue(1);
    const auto key = App::DocumentRevisionKey::objectProperty("QueuedClose", "Integer");
    auto command = makeKindCommand(App::DocumentCommandKind::Close);
    command.expectedRevisions = doc()->collaborationRevisions().capture({key});
    auto handle = doc()->executionHandle();
    auto* originalDocument = doc();

    App::DocumentCommandSubmitOutcome outcome;
    doc()->executionLane()->dispatchToOwner([&] {
        outcome = handle.trySubmit(std::move(command));
        feature->Integer.setValue(2);
    });
    ASSERT_EQ(outcome.result, App::DocumentCommandSubmitResult::Accepted)
        << outcome.diagnostic;
    App::DocumentCommandHandle commandHandle(outcome.commandId, handle.identity());
    ASSERT_TRUE(waitForTerminal(commandHandle));
    const auto snapshot = commandHandle.status();
    auto* liveDocument = App::GetApplication().getDocument(_docName.c_str());
    if (liveDocument != originalDocument) {
        _doc = nullptr;
    }
    ASSERT_EQ(snapshot.state, App::DocumentCommandState::Failed) << snapshot.diagnostic;
    ASSERT_EQ(liveDocument, originalDocument);
    EXPECT_NE(snapshot.diagnostic.find("stale"), std::string::npos) << snapshot.diagnostic;
    EXPECT_EQ(feature->Integer.getValue(), 2);
}

TEST_F(DocumentExecutionLaneTest, FencedRecomputeEnforcesCommandFenceInDetachedNodeCommit)
{
    auto* feature = dynamic_cast<App::FeatureTest*>(
        doc()->addObject("App::FeatureTest", "FencedNode"));
    ASSERT_NE(feature, nullptr);
    feature->Integer.setValue(1);
    const auto integerKey =
        App::DocumentRevisionKey::objectProperty("FencedNode", "Integer");
    const auto modelKey = App::DocumentRevisionKey::objectModel("FencedNode");
    const auto fence = doc()->collaborationRevisions().capture({integerKey, modelKey});
    const auto expectedExecutions = feature->ExecCount.getValue();

    auto command = makeRecomputeCommand("fenced-detached-recompute");
    command.recompute->featureIds = {"FencedNode"};
    command.recompute->force = true;
    command.expectedRevisions = fence;
    std::atomic<int> mutations {0};
    fastsignals::scoped_connection connection = doc()->signalBeforeRecompute.connect(
        [&](const App::Document&) {
            if (mutations.fetch_add(1, std::memory_order_relaxed) == 0) {
                feature->Integer.setValue(2);
            }
        });
    auto handle = doc()->executionHandle();
    const auto outcome = handle.trySubmit(std::move(command));
    ASSERT_EQ(outcome.result, App::DocumentCommandSubmitResult::Accepted)
        << outcome.diagnostic;
    App::DocumentCommandHandle commandHandle(outcome.commandId, handle.identity());
    ASSERT_TRUE(waitForTerminal(commandHandle, tests::scaledTimeout(30s)));
    const auto snapshot = commandHandle.status();
    EXPECT_EQ(mutations.load(std::memory_order_relaxed), 1);
    EXPECT_EQ(feature->Integer.getValue(), 2);
    EXPECT_EQ(feature->ExecCount.getValue(), expectedExecutions);
    EXPECT_EQ(snapshot.state, App::DocumentCommandState::Failed) << snapshot.diagnostic;
    ASSERT_TRUE(snapshot.recompute.has_value());
    EXPECT_EQ(snapshot.recompute->state, App::DocumentCommandRecomputeState::PartialFailure);
    ASSERT_EQ(snapshot.recompute->features.size(), 1U);
    EXPECT_EQ(snapshot.recompute->features.front().state,
              App::DocumentCommandRecomputeFeatureState::Stale);

    Base::PyGILStateLocker gil;
    auto checkConflicts = [&](PyObject* statusObject, const char* key) {
        ASSERT_NE(statusObject, nullptr);
        PyObject* conflicts = PyDict_GetItemString(statusObject, key);
        ASSERT_NE(conflicts, nullptr);
        ASSERT_TRUE(PyList_Check(conflicts));
        ASSERT_EQ(PyList_Size(conflicts), 2);
        bool sawInteger = false;
        bool sawModel = false;
        for (Py_ssize_t index = 0; index < PyList_Size(conflicts); ++index) {
            PyObject* item = PyList_GetItem(conflicts, index);
            ASSERT_NE(item, nullptr);
            ASSERT_TRUE(PyDict_Check(item));
            const char* kind = PyUnicode_AsUTF8(PyDict_GetItemString(item, "kind"));
            const char* subject =
                PyUnicode_AsUTF8(PyDict_GetItemString(item, "subject"));
            ASSERT_NE(kind, nullptr);
            ASSERT_NE(subject, nullptr);
            EXPECT_STREQ(subject, "FencedNode");
            const auto expected =
                PyLong_AsUnsignedLongLong(PyDict_GetItemString(item, "expected"));
            const auto current =
                PyLong_AsUnsignedLongLong(PyDict_GetItemString(item, "current"));
            EXPECT_LT(expected, current);
            if (std::string_view(kind) == "ObjectProperty") {
                const char* property =
                    PyUnicode_AsUTF8(PyDict_GetItemString(item, "property_name"));
                ASSERT_NE(property, nullptr);
                EXPECT_STREQ(property, "Integer");
                sawInteger = true;
            }
            else if (std::string_view(kind) == "ObjectModel") {
                sawModel = true;
            }
        }
        EXPECT_TRUE(sawInteger);
        EXPECT_TRUE(sawModel);
    };

    PyObject* pyCommand = App::makeDocumentCommandHandlePy(commandHandle);
    ASSERT_NE(pyCommand, nullptr);
    PyObject* commandStatus = PyObject_CallMethod(pyCommand, "status", nullptr);
    checkConflicts(commandStatus, "conflicts");
    if (commandStatus) {
        PyObject* recompute = PyDict_GetItemString(commandStatus, "recompute");
        ASSERT_NE(recompute, nullptr);
        checkConflicts(recompute, "conflicts");
        PyObject* features = PyDict_GetItemString(recompute, "features");
        ASSERT_NE(features, nullptr);
        ASSERT_TRUE(PyList_Check(features));
        ASSERT_EQ(PyList_Size(features), 1);
        checkConflicts(PyList_GetItem(features, 0), "conflicts");
    }
    Py_XDECREF(commandStatus);
    Py_DECREF(pyCommand);

    ASSERT_NE(snapshot.recompute->id, 0U);
    PyObject* pyRecompute = new App::RecomputeHandlePy(new App::RecomputeHandle(
        *doc(),
        App::RecomputeCommandHandle(commandHandle, snapshot.recompute->id)));
    ASSERT_NE(pyRecompute, nullptr);
    PyObject* recomputeStatus = PyObject_CallMethod(pyRecompute, "status", nullptr);
    checkConflicts(recomputeStatus, "conflicts");
    if (recomputeStatus) {
        PyObject* features = PyDict_GetItemString(recomputeStatus, "features");
        ASSERT_NE(features, nullptr);
        ASSERT_TRUE(PyList_Check(features));
        ASSERT_EQ(PyList_Size(features), 1);
        checkConflicts(PyList_GetItem(features, 0), "conflicts");
    }
    Py_XDECREF(recomputeStatus);
    Py_DECREF(pyRecompute);
}

// M2: a real property change followed by an unknown identity rolls back, and a
// successful edit is named "Edit" in the undo list.
TEST_F(DocumentExecutionLaneTest, EditCommandRollsBackOnUnknownObject)
{
    auto* feature = dynamic_cast<App::FeatureTest*>(
        doc()->addObject("App::FeatureTest", "EditRollback"));
    ASSERT_NE(feature, nullptr);
    feature->Integer.setValue(1);

    auto handle = doc()->executionHandle();
    App::DocumentCommand editCmd;
    editCmd.kind = App::DocumentCommandKind::Edit;
    editCmd.document = handle.identity();
    editCmd.edit = App::DocumentCommandEditPayload {};
    editCmd.edit->operationId = "test-edit-rollback";
    editCmd.edit->propertyValues.push_back(integerEdit(*doc(), *feature, 7));
    App::DocumentCommandPropertyValue unknown;
    unknown.stableObjectIdentity = "nonexistent-stable-id-1234";
    unknown.propertyName = "Integer";
    unknown.copiedValue = dumpIntegerProperty(9);
    editCmd.edit->propertyValues.push_back(std::move(unknown));

    const auto outcome = handle.trySubmit(std::move(editCmd));
    ASSERT_EQ(outcome.result, App::DocumentCommandSubmitResult::Accepted);

    App::DocumentCommandHandle commandHandle(outcome.commandId, handle.identity());
    ASSERT_TRUE(waitForTerminal(commandHandle, 5s));
    EXPECT_EQ(commandHandle.status().state, App::DocumentCommandState::Failed);
    EXPECT_EQ(feature->Integer.getValue(), 1);

    App::DocumentCommand goodEdit;
    goodEdit.kind = App::DocumentCommandKind::Edit;
    goodEdit.document = handle.identity();
    goodEdit.edit = App::DocumentCommandEditPayload {};
    goodEdit.edit->operationId = "gui.property-editor";
    goodEdit.edit->propertyValues.push_back(integerEdit(*doc(), *feature, 4));
    const auto goodOutcome = handle.trySubmit(std::move(goodEdit));
    ASSERT_EQ(goodOutcome.result, App::DocumentCommandSubmitResult::Accepted);
    App::DocumentCommandHandle goodHandle(goodOutcome.commandId, handle.identity());
    ASSERT_TRUE(waitForTerminal(goodHandle, 5s));
    EXPECT_EQ(goodHandle.status().state, App::DocumentCommandState::Completed);
    EXPECT_EQ(feature->Integer.getValue(), 4);
    const auto undoNames = doc()->getAvailableUndoNames();
    EXPECT_NE(std::find(undoNames.begin(), undoNames.end(), "Edit"), undoNames.end());
    ASSERT_TRUE(doc()->undo());
    EXPECT_EQ(feature->Integer.getValue(), 1);
}

#if defined(FREECAD_DOCUMENTFILEWRITER_TEST_API)
TEST_F(DocumentExecutionLaneTest, StaleCoalescedAdmissionDoesNotBindReceipt)
{
    _blocking->reset();
    auto execution = doc()->executionHandle();
    auto command = makeLaneBlockingRecomputeCommand();
    const auto key = App::DocumentRevisionKey::documentStructure();
    command.expectedRevisions = doc()->collaborationRevisions().capture({key});
    auto first = std::make_shared<App::Internal::DocumentCommandReceipt>();
    const auto accepted = App::Internal::submitRetainedForTesting(execution, command, first);
    ASSERT_TRUE(accepted.accepted()) << accepted.diagnostic;
    ASSERT_TRUE(_blocking->waitUntilStarted());
    (void)doc()->collaborationRevisions().publish({key});
    auto refused = std::make_shared<App::Internal::DocumentCommandReceipt>();
    const auto result = App::Internal::submitRetainedForTesting(execution, command, refused);
    EXPECT_EQ(result.result, App::DocumentCommandSubmitResult::Conflict);
    EXPECT_FALSE(refused);
    EXPECT_EQ(App::Internal::pendingReceiptsForTesting(execution.instanceId()), 1U);
    _blocking->release();
    App::DocumentCommandHandle handle(accepted.commandId, execution.identity());
    ASSERT_TRUE(waitForTerminal(handle, 30s));
}

TEST_F(DocumentExecutionLaneTest, RetainedCoalescedAdmissionSharesAndReleasesReceipt)
{
    _blocking->reset();
    auto execution = doc()->executionHandle();
    auto first = std::make_shared<App::Internal::DocumentCommandReceipt>();
    auto second = std::make_shared<App::Internal::DocumentCommandReceipt>();
    const auto accepted = App::Internal::submitRetainedForTesting(
        execution, makeLaneBlockingRecomputeCommand(), first);
    ASSERT_TRUE(accepted.accepted()) << accepted.diagnostic;
    ASSERT_TRUE(_blocking->waitUntilStarted());
    App::Internal::failNextReceiptBindingForTesting();
    EXPECT_THROW(App::Internal::submitRetainedForTesting(
                     execution, makeLaneBlockingRecomputeCommand(), second),
                 std::bad_alloc);
    EXPECT_EQ(App::Internal::pendingReceiptsForTesting(execution.instanceId()), 1U);
    const auto joined = App::Internal::submitRetainedForTesting(
        execution, makeLaneBlockingRecomputeCommand(), second);
    ASSERT_TRUE(joined.accepted()) << joined.diagnostic;
    EXPECT_EQ(joined.commandId, accepted.commandId);
    EXPECT_EQ(first, second);
    EXPECT_EQ(App::Internal::pendingReceiptsForTesting(execution.instanceId()), 1U);
    auto rejectedReceipt = std::make_shared<App::Internal::DocumentCommandReceipt>();
    const auto rejected = App::Internal::submitRetainedForTesting(
        execution, makeKindCommand(App::DocumentCommandKind::Undo), rejectedReceipt);
    EXPECT_EQ(rejected.result, App::DocumentCommandSubmitResult::Busy);
    EXPECT_FALSE(rejectedReceipt);
    EXPECT_EQ(App::Internal::pendingReceiptsForTesting(execution.instanceId()), 1U);
    std::weak_ptr<App::Internal::DocumentCommandReceipt> weak = first;
    first.reset();
    _blocking->release();
    App::DocumentCommandHandle command(accepted.commandId, execution.identity());
    ASSERT_TRUE(waitForTerminal(command, 30s));
    {
        std::lock_guard lock(second->mutex);
        ASSERT_TRUE(second->terminal);
        EXPECT_EQ(second->terminal->id, accepted.commandId);
        EXPECT_TRUE(second->terminal->terminal());
    }
    EXPECT_EQ(App::Internal::pendingReceiptsForTesting(execution.instanceId()), 0U);
    second.reset();
    EXPECT_TRUE(weak.expired());
}

TEST_F(DocumentExecutionLaneTest, ReleasedReceiptBeforeCompletionCleansRouting)
{
    _blocking->reset();
    auto execution = doc()->executionHandle();
    auto receipt = std::make_shared<App::Internal::DocumentCommandReceipt>();
    const auto accepted = App::Internal::submitRetainedForTesting(
        execution, makeLaneBlockingRecomputeCommand(), receipt);
    ASSERT_TRUE(accepted.accepted()) << accepted.diagnostic;
    ASSERT_TRUE(_blocking->waitUntilStarted());
    std::weak_ptr<App::Internal::DocumentCommandReceipt> weak = receipt;
    receipt.reset();
    EXPECT_TRUE(weak.expired());
    _blocking->release();
    App::DocumentCommandHandle command(accepted.commandId, execution.identity());
    ASSERT_TRUE(waitForTerminal(command, 30s));
    EXPECT_EQ(App::Internal::pendingReceiptsForTesting(execution.instanceId()), 0U);
}

TEST_F(DocumentExecutionLaneTest, PythonRecomputeBindingFailureDoesNotAdmitCommand)
{
    auto execution = doc()->executionHandle();
    App::Internal::failNextReceiptBindingForTesting();
    const std::string script = std::string(R"PY(
import FreeCAD as App
_recompute_binding_rejected = False
try:
    _recompute_binding_handle = App.getDocument(")PY") + _docName + R"PY(").recomputeAsync()
except Exception:
    _recompute_binding_rejected = True
else:
    assert _recompute_binding_handle.wait(30.0)['terminal']
    del _recompute_binding_handle
)PY";
    EXPECT_NO_THROW(Base::Interpreter().runString(script.c_str()));
    // Reset the one-shot seam even when the old path did not consume it.
    App::Internal::failNextReceiptBindingForTesting();
    auto receipt = std::make_shared<App::Internal::DocumentCommandReceipt>();
    EXPECT_THROW(App::Internal::submitRetainedForTesting(
                     execution, makeKindCommand(App::DocumentCommandKind::Undo), receipt),
                 std::bad_alloc);
    EXPECT_EQ(App::Internal::pendingReceiptsForTesting(execution.instanceId()), 0U);
    EXPECT_NO_THROW(Base::Interpreter().runString(
        "assert _recompute_binding_rejected\n"
        "del _recompute_binding_rejected\n"));
}

TEST_F(DocumentExecutionLaneTest, ReceiptBindingFailureDoesNotAdmitCommand)
{
    auto execution = doc()->executionHandle();
    auto receipt = std::make_shared<App::Internal::DocumentCommandReceipt>();
    App::Internal::failNextReceiptBindingForTesting();
    EXPECT_THROW(App::Internal::submitRetainedForTesting(
                     execution, makeKindCommand(App::DocumentCommandKind::Undo), receipt),
                 std::bad_alloc);
    EXPECT_EQ(App::Internal::pendingReceiptsForTesting(execution.instanceId()), 0U);
    const auto outcome = execution.trySubmit(makeKindCommand(App::DocumentCommandKind::Undo));
    ASSERT_TRUE(outcome.accepted()) << outcome.diagnostic;
    App::DocumentCommandHandle command(outcome.commandId, execution.identity());
    ASSERT_TRUE(waitForTerminal(command, 30s));
}
#endif

TEST_F(DocumentExecutionLaneTest, PythonCommandReceiptReportsLiveProgress)
{
    struct Gate
    {
        std::mutex mutex;
        std::condition_variable cv;
        bool entered {false};
        bool release {false};
    };
    auto gate = std::make_shared<Gate>();
    auto held = doc()->executionLane()->postToOwner([gate] {
        std::unique_lock lock(gate->mutex);
        gate->entered = true;
        gate->cv.notify_all();
        gate->cv.wait(lock, [&] { return gate->release; });
    });
    Base::ScopeGuard release([gate] {
        {
            std::lock_guard lock(gate->mutex);
            gate->release = true;
        }
        gate->cv.notify_all();
    });
    {
        std::unique_lock lock(gate->mutex);
        ASSERT_TRUE(gate->cv.wait_for(lock, 30s, [&] { return gate->entered; }));
    }
    const auto script = std::string(R"PY(
import FreeCAD as App
_receipt509live = App.getDocument(")PY") + _docName + R"PY(").undoAsync()
assert not _receipt509live.done()
assert not _receipt509live.status()['terminal']
assert 0.0 <= _receipt509live.progress() <= 1.0
)PY";
    ASSERT_NO_THROW(Base::Interpreter().runString(script.c_str()));
    unsigned long long id = 0;
    {
        Base::PyGILStateLocker gil;
        auto* globals = PyModule_GetDict(PyImport_AddModule("__main__"));
        auto* receipt = PyDict_GetItemString(globals, "_receipt509live");
        ASSERT_NE(receipt, nullptr);
        auto* value = PyObject_CallMethod(receipt, "id", nullptr);
        ASSERT_NE(value, nullptr);
        id = PyLong_AsUnsignedLongLong(value);
        Py_DECREF(value);
        ASSERT_FALSE(PyErr_Occurred());
    }
    {
        std::lock_guard lock(gate->mutex);
        gate->release = true;
    }
    gate->cv.notify_all();
    held.get();
    App::DocumentCommandHandle command(id, doc()->executionHandle().identity());
    ASSERT_TRUE(waitForTerminal(command, 30s));
    ASSERT_NO_THROW(Base::Interpreter().runString(
        "assert _receipt509live.done()\n"
        "assert 0.0 <= _receipt509live.progress() <= 1.0\n"
        "del _receipt509live\n"));
}

TEST_F(DocumentExecutionLaneTest, PythonCloseReceiptRemainsAvailableAfterClose)
{
    const auto name = App::GetApplication().getUniqueDocumentName("receipt509-close");
    auto* closing = App::GetApplication().newDocument(name.c_str(), "testUser");
    ASSERT_NE(closing, nullptr);
    const auto identity = closing->executionHandle().identity();
    Base::ScopeGuard cleanup([name] { closeDocumentAllowingLaneWait(name.c_str()); });
    const auto script = std::string(R"PY(
import FreeCAD as App
_receipt509close = App.getDocument(")PY") + name + R"PY(").closeAsync()
)PY";
    ASSERT_NO_THROW(Base::Interpreter().runString(script.c_str()));
    unsigned long long id = 0;
    {
        Base::PyGILStateLocker gil;
        auto* globals = PyModule_GetDict(PyImport_AddModule("__main__"));
        auto* receipt = PyDict_GetItemString(globals, "_receipt509close");
        ASSERT_NE(receipt, nullptr);
        auto* value = PyObject_CallMethod(receipt, "id", nullptr);
        ASSERT_NE(value, nullptr);
        id = PyLong_AsUnsignedLongLong(value);
        Py_DECREF(value);
        ASSERT_FALSE(PyErr_Occurred());
    }
    App::DocumentCommandHandle command(id, identity);
    ASSERT_TRUE(waitForTerminal(command, 30s));
    ASSERT_NO_THROW(Base::Interpreter().runString(
        "assert _receipt509close.done()\n"
        "assert _receipt509close.status()['state'] == 'Completed'\n"
        "assert 'save_result' not in _receipt509close.status()\n"
        "del _receipt509close\n"));
}

TEST_F(DocumentExecutionLaneTest, PythonCommandReceiptRejectsBusyAdmission)
{
    _blocking->reset();
    auto execution = doc()->executionHandle();
    const auto accepted = execution.trySubmit(makeLaneBlockingRecomputeCommand());
    ASSERT_TRUE(accepted.accepted());
    ASSERT_TRUE(_blocking->waitUntilStarted());
    const auto script = std::string(R"PY(
import FreeCAD as App
try:
    App.getDocument(")PY") + _docName + R"PY(").undoAsync()
except RuntimeError as error:
    assert 'busy' in str(error).lower(), str(error)
else:
    raise AssertionError('busy command unexpectedly accepted')
)PY";
    ASSERT_NO_THROW(Base::Interpreter().runString(script.c_str()));
    _blocking->release();
    App::DocumentCommandHandle command(accepted.commandId, execution.identity());
    ASSERT_TRUE(waitForTerminal(command, 30s));
}

TEST_F(DocumentExecutionLaneTest, PythonCommandReceiptSurvivesHistoryAndClosedDocumentEviction)
{
    struct Cleanup
    {
        ~Cleanup()
        {
            try {
                Base::Interpreter().runString(
                    "if '_receipt509' in globals():\n"
                    "    _receipt509['tmp'].cleanup()\n"
                    "    del _receipt509\n");
            }
            catch (...) {}
        }
    } cleanup;
    const auto identity = doc()->executionHandle().identity();
    const std::string setup = std::string(R"PY(
import FreeCAD as App
import tempfile, os
_receipt509 = {'tmp': tempfile.TemporaryDirectory(prefix='receipt509-')}
_receipt509['doc'] = App.getDocument(")PY") + _docName + R"PY(")
_receipt509['handle'] = _receipt509['doc'].saveAsync(
    os.path.join(_receipt509['tmp'].name, 'retained.FCStd'))
)PY";
    ASSERT_NO_THROW(Base::Interpreter().runString(setup.c_str()));
    unsigned long long id = 0;
    {
        Base::PyGILStateLocker gil;
        auto* globals = PyModule_GetDict(PyImport_AddModule("__main__"));
        auto* state = PyDict_GetItemString(globals, "_receipt509");
        ASSERT_NE(state, nullptr);
        auto* receipt = PyDict_GetItemString(state, "handle");
        ASSERT_NE(receipt, nullptr);
        auto* value = PyObject_CallMethod(receipt, "id", nullptr);
        ASSERT_NE(value, nullptr);
        id = PyLong_AsUnsignedLongLong(value);
        Py_DECREF(value);
        ASSERT_FALSE(PyErr_Occurred());
    }
    App::DocumentCommandHandle first(id, identity);
    ASSERT_TRUE(waitForTerminal(first, 30s));
    ASSERT_EQ(first.status().state, App::DocumentCommandState::Completed);
    ASSERT_NE(first.saveOutcome(), nullptr);
    ASSERT_NO_THROW(Base::Interpreter().runString(
        "_receipt509['expected'] = _receipt509['handle'].status()\n"
        "assert _receipt509['expected']['save_result']['success']\n"));

    auto execution = doc()->executionHandle();
    for (int i = 0; i < 65; ++i) {
        auto outcome = execution.trySubmit(makeKindCommand(App::DocumentCommandKind::Undo));
        ASSERT_TRUE(outcome.accepted()) << outcome.diagnostic;
        App::DocumentCommandHandle command(outcome.commandId, identity);
        ASSERT_TRUE(waitForTerminal(command, 30s));
    }
    ASSERT_NO_THROW(Base::Interpreter().runString(
        "assert _receipt509['handle'].status() == _receipt509['expected']\n"
        "assert _receipt509['handle'].done()\n"));
    closeDocumentAllowingLaneWait(_docName.c_str());
    _doc = nullptr;
    for (int i = 0; i < 33; ++i) {
        const auto name = App::GetApplication().getUniqueDocumentName("receipt509-churn");
        ASSERT_NE(App::GetApplication().newDocument(name.c_str(), "testUser"), nullptr);
        closeDocumentAllowingLaneWait(name.c_str());
    }
    ASSERT_NO_THROW(Base::Interpreter().runString(
        "assert _receipt509['handle'].status() == _receipt509['expected']\n"
        "assert _receipt509['handle'].done()\n"));
}

TEST_F(DocumentExecutionLaneTest, PythonRecomputeCoalescesAndRejectsBusy)
{
    struct Cleanup {
        ~Cleanup() {
            try { Base::Interpreter().runString("globals().pop('_coalesced532', None)"); }
            catch (...) {}
        }
    } cleanup;
    const std::string script = std::string(R"PY(
import FreeCAD as App
doc = App.getDocument(")PY") + _docName + R"PY(")
first = doc.recomputeAsync()
second = doc.recomputeAsync()
assert isinstance(first, App.RecomputeHandle)
assert isinstance(second, App.RecomputeHandle)
assert first.id() != 0 and first.id() == second.id()
live = first.status()
assert live['id'] == first.id() and not live['terminal']
assert not first.done() and not first.poll()
assert first.progress() == live['progress']
assert not first.wait(0.0)['terminal']
try:
    doc.recomputeAsync([], True)
except RuntimeError as error:
    assert 'busy' in str(error).lower(), str(error)
else:
    raise AssertionError('different recompute unexpectedly accepted')
_coalesced532 = {'handle': second}
del first, second, doc, live
)PY";
    // Both submissions run on the lane owner before it can process the first.
    ASSERT_NO_THROW(doc()->executionLane()->dispatchToOwner([&] {
        Base::Interpreter().runString(script.c_str());
    }));
    ASSERT_NO_THROW(Base::Interpreter().runString(R"PY(
handle = _coalesced532['handle']
result = handle.wait(30.0)
assert result['terminal'] and result['id'] == handle.id()
assert handle.status() == result and handle.poll() and handle.done()
del handle, result
)PY"));
}

TEST_F(DocumentExecutionLaneTest, PythonRecomputeReceiptSurvivesHistoryAndClose)
{
    struct Cleanup {
        ~Cleanup() {
            try { Base::Interpreter().runString("globals().pop('_receipt532', None)"); }
            catch (...) {}
        }
    } cleanup;
    const std::string setup = std::string(R"PY(
import FreeCAD as App
_receipt532 = {}
_receipt532['handle'] = App.getDocument(")PY") + _docName + R"PY(").recomputeAsync()
handle = _receipt532['handle']
assert isinstance(handle, App.RecomputeHandle)
assert handle.id() != 0
_receipt532['expected'] = handle.wait(30.0)
assert _receipt532['expected']['terminal']
assert _receipt532['expected']['id'] == handle.id()
assert 'features' in _receipt532['expected'] and 'recompute' not in _receipt532['expected']
del handle
)PY";
    ASSERT_NO_THROW(Base::Interpreter().runString(setup.c_str()));
    auto execution = doc()->executionHandle();
    const auto identity = execution.identity();
    for (int i = 0; i < 65; ++i) {
        auto outcome = execution.trySubmit(makeKindCommand(App::DocumentCommandKind::Undo));
        ASSERT_TRUE(outcome.accepted()) << outcome.diagnostic;
        App::DocumentCommandHandle command(outcome.commandId, identity);
        ASSERT_TRUE(waitForTerminal(command, 30s));
    }
    const char* checkRetained = R"PY(
handle = _receipt532['handle']
assert handle.wait(0.0) == _receipt532['expected'], 'wait'
assert handle.done(), 'done'
assert handle.poll(), 'poll'
assert handle.progress() == _receipt532['expected']['progress'], 'progress'
del handle
)PY";
    ASSERT_NO_THROW(Base::Interpreter().runString(
        "assert _receipt532['handle'].status() == _receipt532['expected'], 'status'"));
    ASSERT_NO_THROW(Base::Interpreter().runString(checkRetained));
    closeDocumentAllowingLaneWait(_docName.c_str());
    _doc = nullptr;
    for (int i = 0; i < 33; ++i) {
        const auto name = App::GetApplication().getUniqueDocumentName("receipt532-churn");
        ASSERT_NE(App::GetApplication().newDocument(name.c_str(), "testUser"), nullptr);
        closeDocumentAllowingLaneWait(name.c_str());
    }
    ASSERT_NO_THROW(Base::Interpreter().runString(
        "assert _receipt532['handle'].status() == _receipt532['expected'], 'status'"));
    ASSERT_NO_THROW(Base::Interpreter().runString(checkRetained));
}

TEST_F(DocumentExecutionLaneTest, PythonRecomputeReceiptReportsCancellation)
{
    struct Cleanup {
        ~Cleanup() {
            try { Base::Interpreter().runString("globals().pop('_cancel532', None)"); }
            catch (...) {}
        }
    } cleanup;
    const std::string script = std::string(R"PY(
import FreeCAD as App
_cancel532 = App.getDocument(")PY") + _docName + R"PY(").recomputeAsync()
assert _cancel532.cancel('receipt cancellation')
)PY";
    ASSERT_NO_THROW(doc()->executionLane()->dispatchToOwner([&] {
        Base::Interpreter().runString(script.c_str());
    }));
    ASSERT_NO_THROW(Base::Interpreter().runString(R"PY(
result = _cancel532.wait(30.0)
assert result['terminal'] and result['state'] == 'cancelled', result
assert result['id'] == _cancel532.id()
assert _cancel532.status() == result and _cancel532.done() and _cancel532.poll()
del result
)PY"));
}

TEST_F(DocumentExecutionLaneTest, PythonRecomputeReceiptReportsFeatureFailure)
{
    const std::string script = std::string(R"PY(
import FreeCAD as App
doc = App.getDocument(")PY") + _docName + R"PY(")
feature = doc.addObject('App::FeatureTest', 'Failure532')
feature.ExceptionType = 1
handle = doc.recomputeAsync([feature], True)
result = handle.wait(30.0)
assert result['terminal'] and result['state'] == 'partial_failure', result
assert result['id'] == handle.id() and result['failed'] > 0, result
assert result['diagnostic'] and isinstance(result['conflicts'], list), result
assert any(item['feature'] == 'Failure532' and item['state'] == 'failed'
           and item['diagnostic'] and isinstance(item['conflicts'], list)
           for item in result['features']), result
assert handle.status() == result and handle.done() and handle.poll()
del result, handle, feature, doc
)PY";
    ASSERT_NO_THROW(Base::Interpreter().runString(script.c_str()));
}

#if defined(FREECAD_DOCUMENTFILEWRITER_TEST_API)
TEST_F(DocumentExecutionLaneTest, SaveHandleRetainsWriterOutcome)
{
    // Restore any pre-existing global, even if a test assertion exits early.
    struct Cleanup {
        PyObject* previous {nullptr};
        Cleanup() {
            Base::PyGILStateLocker gil;
            auto* globals = PyModule_GetDict(PyImport_AddModule("__main__"));
            previous = Py_XNewRef(PyDict_GetItemString(globals, "_s217"));
        }
        ~Cleanup() {
            Base::PyGILStateLocker gil;
            auto* globals = PyModule_GetDict(PyImport_AddModule("__main__"));
            auto* state = PyDict_GetItemString(globals, "_s217");
            if (state && state != previous && PyDict_Check(state)) {
                try {
                    Base::Interpreter().runString(
                        "if globals()['_s217'].get('tmp'):\n"
                        "    if globals()['_s217'].get('handle') and not globals()['_s217']['handle'].done():\n"
                        "        globals()['_s217']['tmp']._finalizer.detach()\n"
                        "    else:\n"
                        "        globals()['_s217']['tmp'].cleanup()\n");
                } catch (...) {}
                // exec uses this dictionary as its globals, including a reference to itself.
                PyDict_Clear(state);
            }
            if (previous) {
                if (PyDict_SetItemString(globals, "_s217", previous) < 0) {
                    PyErr_Clear();
                }
                Py_DECREF(previous);
            } else if (PyDict_DelItemString(globals, "_s217") < 0) {
                PyErr_Clear();
            }
        }
    } cleanup;
    struct SaveTerminalGate
    {
        std::thread::id ownerThreadId {};
        std::mutex mutex;
        std::condition_variable cv;
        std::size_t entered {0};
        std::size_t released {0};
    };
    static std::mutex activeGateMutex;
    static std::shared_ptr<SaveTerminalGate> activeGate;
    auto gate = std::make_shared<SaveTerminalGate>();
    auto* lane = doc()->executionLane();
    ASSERT_NE(lane, nullptr);
    gate->ownerThreadId = lane->ownerThreadId();
    {
        std::lock_guard lock(activeGateMutex);
        activeGate = gate;
    }
    Base::ScopeGuard gateCleanup([gate] {
        App::Internal::DocumentExecutionLaneTestAccess::setTerminalSnapshotVisibleHook(nullptr);
        {
            std::lock_guard lock(gate->mutex);
            gate->released = static_cast<std::size_t>(-1);
        }
        gate->cv.notify_all();
        std::lock_guard lock(activeGateMutex);
        if (activeGate == gate) {
            activeGate.reset();
        }
    });
    App::Internal::DocumentExecutionLaneTestAccess::setTerminalSnapshotVisibleHook(+[] {
        std::shared_ptr<SaveTerminalGate> current;
        {
            std::lock_guard lock(activeGateMutex);
            current = activeGate;
        }
        if (!current || std::this_thread::get_id() != current->ownerThreadId) {
            return;
        }
        std::unique_lock lock(current->mutex);
        const std::size_t ticket = ++current->entered;
        current->cv.notify_all();
        current->cv.wait(lock, [&] { return current->released >= ticket; });
    });
    ASSERT_NE(doc()->addObject("App::FeatureTest", "Receipt217Marker"), nullptr);
    ASSERT_NO_THROW(Base::Interpreter().runString("_s217 = {}\n_s217['_s217'] = _s217\n"));
    const auto runScoped = [](const std::string& script) {
        const auto wrapped = "exec(r\'\'\'" + script + "\'\'\', _s217)\n";
        Base::Interpreter().runString(wrapped.c_str());
    };
    const std::string setup = std::string(R"PY(
import FreeCAD as App
import pathlib, tempfile, zipfile
_s217['tmp'] = tempfile.TemporaryDirectory(prefix='fc-save217-')
_s217['dir'] = pathlib.Path(_s217['tmp'].name)
_s217['doc'] = App.getDocument(")PY") + _docName + R"PY(")
_s217['success'] = _s217['dir'] / 'success.FCStd'
_s217['late'] = _s217['dir'] / 'late.FCStd'
_s217['late'].write_bytes(b'old destination')
)PY";
    ASSERT_NO_THROW(runScoped(setup));
    auto waitPythonHandle = [&]() {
        unsigned long long id = 0;
        {
            Base::PyGILStateLocker gil;
            PyObject* main = PyImport_AddModule("__main__");
            ASSERT_NE(main, nullptr);
            PyObject* vars = PyDict_GetItemString(PyModule_GetDict(main), "_s217");
            ASSERT_NE(vars, nullptr);
            PyObject* receipt = PyDict_GetItemString(vars, "handle");
            ASSERT_NE(receipt, nullptr);
            PyObject* idObj = PyObject_CallMethod(receipt, "id", nullptr);
            ASSERT_NE(idObj, nullptr);
            id = PyLong_AsUnsignedLongLong(idObj);
            Py_DECREF(idObj);
            ASSERT_FALSE(PyErr_Occurred());
        }
        App::DocumentCommandHandle handle(id, doc()->executionHandle().identity());
        {
            std::unique_lock lock(gate->mutex);
            const std::size_t expected = gate->released + 1;
            ASSERT_TRUE(gate->cv.wait_for(lock, 30s, [&] {
                return gate->entered >= expected;
            }));
        }
        ASSERT_TRUE(waitForTerminal(handle, 30s));
        ASSERT_NE(handle.saveOutcome(), nullptr);
        {
            std::lock_guard lock(gate->mutex);
            gate->released = gate->entered;
        }
        gate->cv.notify_all();
    };

    ASSERT_NO_THROW(runScoped(
        "_s217['handle'] = _s217['doc'].saveAsync(str(_s217['success']))\n"));
    ASSERT_NO_FATAL_FAILURE(waitPythonHandle());
    ASSERT_NO_THROW(runScoped(R"PY(
h = _s217['handle']; snap = h.status(); result = snap['save_result']
assert snap['id'] == h.id() and snap['state'] == 'Completed', snap
assert result['success'] and result['file_written'] and result['durability_verified'], result
assert result['target_path'] == str(_s217['success']) and not result['error_code'], result
with zipfile.ZipFile(_s217['success']) as z:
    assert z.testzip() is None and b'Receipt217Marker' in z.read('Document.xml')
assert h.status()['save_result'] == result
)PY"));

    auto injection = App::Internal::setDocumentFileWriterRequestDecoratorForTesting(
        [](App::Internal::DocumentFileReplacementRequest& request) {
            request.testFault = App::Internal::DocumentFileWriterTestFault::
                AfterReplacementBeforeVerification;
        });
    ASSERT_NO_THROW(runScoped(R"PY(
_s217['doc'].getObject('Receipt217Marker').Label = 'CanonicalSaveReceiptMarker'
_s217['handle'] = _s217['doc'].saveAsync()
)PY"));
    ASSERT_NO_FATAL_FAILURE(waitPythonHandle());
    ASSERT_NO_THROW(runScoped(R"PY(
h = _s217['handle']; snap = h.status(); result = snap['save_result']
assert snap['id'] == h.id() and snap['state'] == 'Failed', snap
assert not result['success'] and result['file_written'] and not result['durability_verified'], result
assert result['target_path'] == str(_s217['success']), result
assert result['error_code'] == 'TEST_INJECTED_REPLACEMENT_VERIFICATION_FAILURE', result
assert 'Injected failure' in result['message'], result
with zipfile.ZipFile(_s217['success']) as z:
    assert z.testzip() is None and b'CanonicalSaveReceiptMarker' in z.read('Document.xml')
assert h.status()['save_result'] == result
)PY"));
    ASSERT_NO_THROW(runScoped(
        "_s217['handle'] = _s217['doc'].saveAsync(str(_s217['late']), True)\n"));
    ASSERT_NO_FATAL_FAILURE(waitPythonHandle());
    injection.reset();
    ASSERT_NO_THROW(runScoped(R"PY(
h = _s217['handle']; snap = h.status(); result = snap['save_result']
assert snap['id'] == h.id() and snap['state'] == 'Failed', snap
assert not result['success'] and result['file_written'] and not result['durability_verified'], result
assert result['target_path'] == str(_s217['late']), result
assert result['error_code'] == 'TEST_INJECTED_REPLACEMENT_VERIFICATION_FAILURE', result
assert 'Injected failure' in result['message'], result
assert _s217['late'].read_bytes() != b'old destination'
with zipfile.ZipFile(_s217['late']) as z:
    assert z.testzip() is None and b'Receipt217Marker' in z.read('Document.xml')
assert h.status()['save_result'] == result
)PY"));

}
#endif

TEST_F(DocumentExecutionLaneTest, SaveBindingsWriteFiles)
{
    const std::string script = std::string(R"PY(
import FreeCAD as App
import pathlib, tempfile
doc = App.getDocument(")PY")
        + _docName + R"PY(")
doc.addObject("App::FeatureTest", "SaveBindingMarker")
with tempfile.TemporaryDirectory() as directory:
    root = pathlib.Path(directory)
    legacy = root / "legacy.FCStd"
    doc.saveAs(str(legacy))
    assert legacy.is_file()
    policy = root / "policy.FCStd"
    assert doc.saveAsWithPolicy(str(policy))["success"]
    assert policy.is_file()
    outcome = root / "outcome.FCStd"
    assert doc.saveAsWithOutcome(str(outcome))["success"]
    assert outcome.is_file()
    explicit_hash = root / "explicit-hash.FCStd"
    assert doc.saveAsWithOutcome(str(explicit_hash), False, "")["success"]
    assert explicit_hash.is_file()
    copy = root / "copy.FCStd"
    doc.saveCopy(str(copy))
    assert copy.is_file()
    copy_outcome = root / "copy-outcome.FCStd"
    assert doc.saveCopyWithOutcome(str(copy_outcome))["success"]
    assert copy_outcome.is_file()
)PY";
    EXPECT_NO_THROW(Base::Interpreter().runString(script.c_str()));
}

// M10: Canonical saveAsync with no FileName fails with the expected diagnostic.
TEST_F(DocumentExecutionLaneTest, SaveAsyncWithNoFileNameFailsWithDiagnostic)
{
    // doc() should have an empty FileName (not saved yet).
    const char* fn = doc()->FileName.getValue();
    ASSERT_TRUE(!fn || *fn == '\0') << "Test expects an unsaved document";

    auto handle = doc()->executionHandle();
    App::DocumentCommand saveCmd;
    saveCmd.kind = App::DocumentCommandKind::Save;
    saveCmd.document = handle.identity();
    // No save payload = canonical save.

    const auto outcome = handle.trySubmit(std::move(saveCmd));
    ASSERT_EQ(outcome.result, App::DocumentCommandSubmitResult::Accepted);

    App::DocumentCommandHandle commandHandle(outcome.commandId, handle.identity());
    ASSERT_TRUE(waitForTerminal(commandHandle, 5s));
    EXPECT_EQ(commandHandle.status().state, App::DocumentCommandState::Failed);
    EXPECT_NE(commandHandle.status().diagnostic.find("no file name"), std::string::npos)
        << "Diagnostic must mention 'no file name', got: "
        << commandHandle.status().diagnostic;
}

// L5: Force is a boolean field on the payload, not encoded in coalescingKey.
TEST_F(DocumentExecutionLaneTest, ForceFieldOnRecomputePayload)
{
    auto* feature = dynamic_cast<App::FeatureTest*>(
        doc()->addObject("App::FeatureTest", "ForceFieldObj"));
    ASSERT_NE(feature, nullptr);

    auto handle = doc()->executionHandle();
    App::DocumentCommand cmd;
    cmd.kind = App::DocumentCommandKind::Recompute;
    cmd.document = handle.identity();
    cmd.recompute = App::DocumentCommandRecomputePayload {};
    cmd.recompute->coalescingKey = "force-field-test";
    cmd.recompute->force = true;  // L5: use the field, not the key string
    EXPECT_TRUE(cmd.recompute->force);
    EXPECT_EQ(cmd.recompute->coalescingKey.find("force;"), std::string::npos)
        << "L5: force must not be encoded as 'force;' in coalescingKey";

    const auto outcome = handle.trySubmit(std::move(cmd));
    EXPECT_EQ(outcome.result, App::DocumentCommandSubmitResult::Accepted);

    App::DocumentCommandHandle commandHandle(outcome.commandId, handle.identity());
    ASSERT_TRUE(waitForTerminal(commandHandle, 5s));
}

// L6: cancelCommand stores reason in the diagnostic.
TEST_F(DocumentExecutionLaneTest, CancelCommandStoresReason)
{
    _blocking->reset();

    auto handle = doc()->executionHandle();
    const auto outcome = handle.trySubmit(makeLaneBlockingRecomputeCommand());
    ASSERT_EQ(outcome.result, App::DocumentCommandSubmitResult::Accepted);
    ASSERT_TRUE(_blocking->waitUntilStarted(5s));

    App::DocumentCommandHandle commandHandle(outcome.commandId, handle.identity());
    const std::string cancelReason = "test cancellation reason L6";
    EXPECT_TRUE(commandHandle.cancel(cancelReason));

    // After cancel the diagnostic should contain the reason.
    const auto snap = commandHandle.status();
    EXPECT_NE(snap.diagnostic.find("test cancellation reason L6"), std::string::npos)
        << "Cancel reason must appear in diagnostic, got: " << snap.diagnostic;

    _blocking->release();
}

// N1: a close marshalled onto a thread that is not the lane owner must succeed
// and must not leave the document behind with a dead lane.
TEST_F(DocumentExecutionLaneTest, GuiMarshalledCloseRemovesDocument)
{
    const std::string name = doc()->getName();
    auto handle = doc()->executionHandle();
    GuiCloseDispatcher dispatcher;
    App::DocumentCommand closeCmd;
    closeCmd.kind = App::DocumentCommandKind::Close;
    closeCmd.document = handle.identity();
    const auto outcome = handle.trySubmit(std::move(closeCmd));
    ASSERT_EQ(outcome.result, App::DocumentCommandSubmitResult::Accepted);
    ASSERT_TRUE(dispatcher.runOne(5s));
    App::DocumentCommandHandle commandHandle(outcome.commandId, handle.identity());
    ASSERT_TRUE(waitForTerminal(commandHandle, 5s));
    EXPECT_EQ(commandHandle.status().state, App::DocumentCommandState::Completed);
    EXPECT_EQ(commandHandle.status().kind, App::DocumentCommandKind::Close);
    EXPECT_EQ(App::GetApplication().getDocument(name.c_str()), nullptr);
    _doc = nullptr;
}

TEST_F(DocumentExecutionLaneTest, GuiMarshalledCloseAdmitsMarshalledThreadWriters)
{
    auto* feature = dynamic_cast<App::FeatureTest*>(
        doc()->addObject("App::FeatureTest", "CloseWriter"));
    ASSERT_NE(feature, nullptr);
    feature->Integer.setValue(1);

    const std::string name = doc()->getName();
    auto handle = doc()->executionHandle();
    GuiCloseDispatcher dispatcher;
    bool guiWriterSucceeded = false;
    bool foreignWriterRejected = false;
    const fastsignals::scoped_connection admission =
        App::GetApplication().signalBeforeCloseDocumentAdmission.connect(
            [&](App::Document& document) {
                if (&document != doc()) {
                    return;
                }
                feature->Integer.setValue(2);
                guiWriterSucceeded = true;
                std::thread foreign([&] {
                    try {
                        feature->Integer.setValue(3);
                    }
                    catch (const Base::Exception&) {
                        foreignWriterRejected = true;
                    }
                    catch (...) {
                    }
                });
                foreign.join();
            });

    App::DocumentCommand closeCmd;
    closeCmd.kind = App::DocumentCommandKind::Close;
    closeCmd.document = handle.identity();
    closeCmd.notifyBeforeClose = true;
    const auto outcome = handle.trySubmit(std::move(closeCmd));
    ASSERT_EQ(outcome.result, App::DocumentCommandSubmitResult::Accepted);
    ASSERT_TRUE(dispatcher.runOne(5s));
    App::DocumentCommandHandle commandHandle(outcome.commandId, handle.identity());
    ASSERT_TRUE(waitForTerminal(commandHandle, 5s));
    EXPECT_EQ(commandHandle.status().state, App::DocumentCommandState::Completed)
        << commandHandle.status().diagnostic;
    EXPECT_TRUE(guiWriterSucceeded);
    EXPECT_TRUE(foreignWriterRejected);
    EXPECT_EQ(App::GetApplication().getDocument(name.c_str()), nullptr);
    _doc = nullptr;
}

// Opening or restoring a document from an RPC worker activates it there.
// signalActiveDocument then ran GUI observers (the tree widget) off the GUI
// thread: "QBasicTimer::start: Timers cannot be started from another thread".
TEST_F(DocumentExecutionLaneTest, ActiveDocumentSignalRunsOnTheMainThread)
{
    GuiCloseDispatcher dispatcher;
    std::thread::id observed;
    fastsignals::scoped_connection connection =
        App::GetApplication().signalActiveDocument.connect(
            [&observed](const App::Document&) { observed = std::this_thread::get_id(); });

    std::jthread worker([this] { App::GetApplication().setActiveDocument(doc()); });

    ASSERT_TRUE(dispatcher.runOne(5s)) << "signalActiveDocument was not marshalled";
    worker.join();
    EXPECT_EQ(observed, std::this_thread::get_id());
}

// N3: wait() round-trips a C++ commit result. A Py::Dict stored in the promise
// aborts on MSVC when the owner assigns it without the GIL.
TEST_F(DocumentExecutionLaneTest, AsyncMutationWaitReturnsCommitDict)
{
    const std::string script = std::string(R"PY(
import FreeCAD as App
doc = App.getDocument(")PY")
        + doc()->getName() + R"PY(")
def cb():
    doc.addObject("App::FeatureTest", "AsyncMade")
handle = doc.commitCompatibilityMutationAsync(cb, structural=True, recompute=False)
result = handle["wait"](10.0)
if not isinstance(result, dict) or not result.get("committed"):
    raise RuntimeError("async wait did not return a committed dict: %r" % (result,))
if doc.getObject("AsyncMade") is None:
    raise RuntimeError("async mutation did not create the object")
)PY";
    EXPECT_NO_THROW(Base::Interpreter().runString(script.c_str()));
}

#ifdef FREECAD_DOCUMENTFILEWRITER_TEST_API
TEST_F(DocumentExecutionLaneTest, AsyncMutationWaitAdmitsOnlyOneObserver)
{
    struct WaitEntranceHook
    {
        WaitEntranceHook()
        {
            App::Internal::setCompatibilityWaitEntranceHookForTesting([]() noexcept {
                PyObject* main = PyImport_AddModule("__main__");
                PyObject* event = main
                    ? PyDict_GetItemString(PyModule_GetDict(main), "_wait939_entered")
                    : nullptr;
                PyObject* result = event ? PyObject_CallMethod(event, "set", nullptr) : nullptr;
                if (!result) {
                    PyErr_Clear();
                    ADD_FAILURE() << "Could not signal the admitted wait observer";
                }
                Py_XDECREF(result);
            });
        }
        ~WaitEntranceHook()
        {
            App::Internal::setCompatibilityWaitEntranceHookForTesting(nullptr);
        }
    } hook;
    const std::string script = std::string(R"PY(
import threading
import FreeCAD as App
doc = App.getDocument(")PY")
        + doc()->getName() + R"PY(")
_wait939_entered = threading.Event()
gate = threading.Event()
results = []
def cb():
    assert gate.wait(10.0)
    doc.addObject("App::FeatureTest", "ObservedOnce")
handle = doc.commitCompatibilityMutationAsync(cb, structural=True, recompute=False)
def observe():
    try:
        results.append(handle["wait"](10.0))
    except Exception as exc:
        results.append(exc)
worker = threading.Thread(target=observe)
worker.start()
try:
    assert _wait939_entered.wait(10.0)
    try:
        handle["wait"](0.0)
    except RuntimeError as exc:
        assert "already in progress" in str(exc), exc
    else:
        raise AssertionError("the receipt admitted a second observer")
finally:
    gate.set()
    worker.join(10.0)
assert not worker.is_alive()
assert len(results) == 1 and isinstance(results[0], dict) and results[0].get("committed"), results
)PY";
    EXPECT_NO_THROW(Base::Interpreter().runString(script.c_str()));
}

TEST_F(DocumentExecutionLaneTest, AsyncMutationWaitRetainsResultWhenConversionFails)
{
    struct ConversionFailure
    {
        ConversionFailure()
        {
            App::Internal::setCompatibilityResultConversionFailureForTesting(true);
        }
        ~ConversionFailure()
        {
            App::Internal::setCompatibilityResultConversionFailureForTesting(false);
        }
    } failure;
    const std::string script = std::string(R"PY(
import FreeCAD as App
doc = App.getDocument(")PY")
        + doc()->getName() + R"PY(")
def cb():
    doc.addObject("App::FeatureTest", "RetainedMutationResult")
handle = doc.commitCompatibilityMutationAsync(cb, structural=True, recompute=False)
try:
    handle["wait"](10.0)
except ValueError as exc:
    assert "test result conversion failure" in str(exc), exc
else:
    raise AssertionError("expected the test conversion failure")
result = handle["wait"](10.0)
assert isinstance(result, dict) and result.get("committed"), result
assert doc.getObject("RetainedMutationResult") is not None
try:
    handle["wait"](10.0)
except RuntimeError as exc:
    assert "result already consumed" in str(exc), exc
else:
    raise AssertionError("the result was returned more than once")
)PY";
    EXPECT_NO_THROW(Base::Interpreter().runString(script.c_str()));
}
#endif

TEST_F(DocumentExecutionLaneTest, AsyncMutationWaitPreservesCallbackFailure)
{
    const std::string script = std::string(R"PY(
import FreeCAD as App
doc = App.getDocument(")PY")
        + doc()->getName() + R"PY(")
def cb():
    doc.addObject("App::FeatureTest", "RollbackFailedCallback")
    raise ValueError("callback failed")
handle = doc.commitCompatibilityMutationAsync(cb, structural=True, recompute=False)
try:
    handle["wait"](10.0)
except ValueError as exc:
    assert "callback failed" in str(exc), exc
else:
    raise AssertionError("the callback error was lost")
assert doc.getObject("RollbackFailedCallback") is None
try:
    handle["wait"](10.0)
except RuntimeError as exc:
    assert "result already consumed" in str(exc), exc
else:
    raise AssertionError("the callback error was returned more than once")
)PY";
    EXPECT_NO_THROW(Base::Interpreter().runString(script.c_str()));
}

// N3: a timed wait() that expires raises TimeoutError. Python 3.12 rejects %g in
// PyErr_Format and raised SystemError, so pollers treated a timeout as failure.
TEST_F(DocumentExecutionLaneTest, AsyncMutationWaitTimeoutRaisesTimeoutError)
{
    const std::string script = std::string(R"PY(
import threading
import FreeCAD as App
doc = App.getDocument(")PY")
        + doc()->getName() + R"PY(")
gate = threading.Event()
def cb():
    gate.wait(10.0)
    doc.addObject("App::FeatureTest", "AsyncAfterTimeout")
handle = doc.commitCompatibilityMutationAsync(cb, structural=True, recompute=False)
try:
    handle["wait"](0.05)
except TimeoutError as exc:
    if "0.05 seconds" not in str(exc):
        raise RuntimeError("unexpected timeout message: %s" % exc)
else:
    raise RuntimeError("timed wait() returned before the mutation finished")
finally:
    gate.set()
result = handle["wait"](10.0)
if not isinstance(result, dict) or not result.get("committed"):
    raise RuntimeError("wait() after a timeout did not commit: %r" % (result,))
)PY";
    EXPECT_NO_THROW(Base::Interpreter().runString(script.c_str()));
}

// Issue 602: invalid timeout domains are rejected before waiting; the ready
// result stays available for a later successful wait.
TEST_F(DocumentExecutionLaneTest, AsyncMutationWaitRejectsInvalidTimeoutDomains)
{
    struct Cleanup
    {
        ~Cleanup()
        {
            try {
                Base::Interpreter().runString(
                    "globals().pop('_timeout602', None)");
            }
            catch (...) {}
        }
    } cleanup;
    const std::string setup = std::string(R"PY(
import FreeCAD as App
doc = App.getDocument(")PY")
        + doc()->getName() + R"PY(")
def cb():
    doc.addObject("App::FeatureTest", "AsyncTimeoutDomain")
_timeout602 = doc.commitCompatibilityMutationAsync(
    cb, structural=True, recompute=False)
)PY";
    ASSERT_NO_THROW(Base::Interpreter().runString(setup.c_str()));

    // A barrier posted after the async mutation guarantees its receipt is ready.
    auto barrier = doc()->executionLane()->postToOwner([] {});
    ASSERT_EQ(barrier.wait_for(10s), std::future_status::ready);
    ASSERT_NO_THROW(barrier.get());

    const std::string check = R"PY(
handle = _timeout602
for timeout in (float("nan"), float("inf"), float("-inf"), 86400.5, 1e300):
    try:
        handle["wait"](timeout)
    except ValueError as exc:
        if "timeout must be finite" not in str(exc):
            raise RuntimeError("unexpected timeout error: %s" % exc)
    else:
        raise AssertionError(
            "wait(%r) accepted an invalid timeout" % (timeout,))
result = handle["wait"](-1.0)
if not isinstance(result, dict) or not result.get("committed"):
    raise RuntimeError("valid wait after invalid timeouts did not commit: %r" % (result,))
if doc.getObject("AsyncTimeoutDomain") is None:
    raise RuntimeError("async mutation did not create the object")
try:
    handle["wait"](10.0)
except RuntimeError as exc:
    if "result already consumed" not in str(exc):
        raise RuntimeError("unexpected post-consume error: %s" % exc)
else:
    raise RuntimeError("completed async receipt succeeded twice")
del handle, result, doc, cb
)PY";
    EXPECT_NO_THROW(Base::Interpreter().runString(check.c_str()));
}

// N3: wait() on the thread the hooks call the GUI thread must refuse.
TEST_F(DocumentExecutionLaneTest, AsyncMutationWaitRefusesGuiThread)
{
    struct Hooks
    {
        Hooks()
        {
            App::MainThreadSignalConfig::setHooks(
                [] { return true; },
                [](std::function<void()>&& fn, bool) { fn(); });
        }
        ~Hooks()
        {
            App::MainThreadSignalConfig::setHooks(nullptr, nullptr);
        }
    };
    const std::string script = std::string(R"PY(
import FreeCAD as App
doc = App.getDocument(")PY")
        + doc()->getName() + R"PY(")
def cb():
    doc.addObject("App::FeatureTest", "GuiWaitRefused")
handle = doc.commitCompatibilityMutationAsync(cb, structural=True, recompute=False)
refused = False
try:
    handle["wait"]()
except Exception as exc:
    refused = "would block" in str(exc) or type(exc).__name__ == "DocumentWouldBlock"
if not refused:
    raise RuntimeError("GUI-thread wait() was not refused")
)PY";
    {
        Hooks hooks;
        EXPECT_NO_THROW(Base::Interpreter().runString(script.c_str()));
    }
    // The mutation was posted before the refusal. Finish it off the GUI thread
    // so TearDown is not left with a busy lane. The handle lives in Python.
    const std::string finish = R"PY(
result = handle["wait"](10.0)
if not isinstance(result, dict):
    raise RuntimeError("wait() did not return a dict after the GUI refusal")
)PY";
    EXPECT_NO_THROW(Base::Interpreter().runString(finish.c_str()));
}

TEST_F(DocumentExecutionLaneTest, AsyncMutationWaitRefusesPendingSelfWaitOnOwner)
{
    const std::string script = std::string(R"PY(
import threading
import FreeCAD as App
doc = App.getDocument(")PY")
        + doc()->getName() + R"PY(")
gate = threading.Event()
owner_checked = threading.Event()
holder = {}
refusals = []
def cb():
    try:
        assert gate.wait(10.0), "timed out waiting for async mutation handle"
        handle = holder["handle"]
        try:
            handle["wait"](0.05)
        except Exception as exc:
            refusals.append((type(exc).__name__, str(exc), isinstance(exc, RuntimeError)))
            if type(exc).__name__ == "DocumentWouldBlock":
                for call_args in ((), (0.0,)):
                    try:
                        handle["wait"](*call_args)
                    except Exception as follow_exc:
                        refusals.append((
                            type(follow_exc).__name__,
                            str(follow_exc),
                            isinstance(follow_exc, getattr(App, "DocumentWouldBlock", ())),
                        ))
                    else:
                        raise AssertionError(f"pending owner wait{call_args!r} did not raise")
        else:
            raise AssertionError("pending owner wait(0.05) did not raise")
        doc.addObject("App::FeatureTest", "PendingOwnerSelfRefused")
    finally:
        owner_checked.set()
holder["handle"] = doc.commitCompatibilityMutationAsync(cb, structural=True, recompute=False)
gate.set()
assert owner_checked.wait(10.0), "owner callback did not finish self-wait check"
result = holder["handle"]["wait"](10.0)
if not isinstance(result, dict) or not result.get("committed"):
    raise RuntimeError("wait() after pending owner refusal did not commit: %r" % (result,))
if doc.getObject("PendingOwnerSelfRefused") is None:
    raise RuntimeError("accepted async mutation did not apply after owner refusal")
try:
    holder["handle"]["wait"](10.0)
except RuntimeError as exc:
    if "result already consumed" not in str(exc):
        raise RuntimeError("unexpected post-consume error: %s" % exc)
else:
    raise RuntimeError("consumed async mutation receipt succeeded twice")
if len(refusals) != 3 or any(name != "DocumentWouldBlock" or not ok for name, _, ok in refusals):
    raise RuntimeError("expected three DocumentWouldBlock refusals on owner, got: %r" % (refusals,))
del gate, owner_checked, holder, refusals, cb, result, doc
)PY";
    try {
        Base::Interpreter().runString(script.c_str());
    }
    catch (const Base::Exception& exc) {
        ADD_FAILURE() << exc.what();
    }
}

TEST_F(DocumentExecutionLaneTest, AsyncMutationWaitRefusesQueuedPendingOwnerWaitThenReadsCompletedOnOwner)
{
    auto* lane = doc()->executionLane();
    ASSERT_NE(lane, nullptr);

    std::promise<void> ownerEntered;
    auto entered = ownerEntered.get_future();
    std::promise<void> handleReady;
    auto ready = handleReady.get_future();
    bool signalledReady = false;
    struct SignalReadyGuard
    {
        std::promise<void>& promise;
        bool& signalled;
        ~SignalReadyGuard()
        {
            if (!signalled) {
                promise.set_value();
                signalled = true;
            }
        }
    } readyGuard {handleReady, signalledReady};

    auto ownerBlocker = lane->postToOwner([&] {
        ownerEntered.set_value();
        if (ready.wait_for(10s) != std::future_status::ready) {
            return;
        }
        Base::Interpreter().runString(R"PY(
try:
    _owner785_handle["wait"](0.05)
except Exception as exc:
    _owner785_refusals.append((type(exc).__name__, str(exc), isinstance(exc, RuntimeError)))
    if type(exc).__name__ == "DocumentWouldBlock":
        try:
            _owner785_handle["wait"]()
        except Exception as follow_exc:
            _owner785_refusals.append((
                type(follow_exc).__name__,
                str(follow_exc),
                isinstance(follow_exc, getattr(_owner785_app, "DocumentWouldBlock", ())),
            ))
        else:
            raise AssertionError("queued pending owner wait() did not raise")
else:
    raise AssertionError("queued pending owner wait(0.05) did not raise")
)PY");
    });
    ASSERT_EQ(entered.wait_for(10s), std::future_status::ready);

    const std::string setupScript = std::string(R"PY(
import FreeCAD as _owner785_app
_owner785_doc = _owner785_app.getDocument(")PY")
        + doc()->getName() + R"PY(")
_owner785_refusals = []
def _owner785_cb():
    _owner785_doc.addObject("App::FeatureTest", "QueuedOwnerCompleted")
_owner785_handle = _owner785_doc.commitCompatibilityMutationAsync(
    _owner785_cb, structural=True, recompute=False)
)PY";
    ASSERT_NO_THROW(Base::Interpreter().runString(setupScript.c_str()));

    handleReady.set_value();
    signalledReady = true;

    ASSERT_EQ(ownerBlocker.wait_for(10s), std::future_status::ready);
    EXPECT_NO_THROW(ownerBlocker.get());

    // A barrier posted after the async mutation guarantees the receipt is ready.
    auto barrier = lane->postToOwner([] {});
    ASSERT_EQ(barrier.wait_for(10s), std::future_status::ready);
    ASSERT_NO_THROW(barrier.get());

#ifdef FREECAD_DOCUMENTFILEWRITER_TEST_API
    struct ConversionFailure
    {
        ConversionFailure()
        {
            App::Internal::setCompatibilityResultConversionFailureForTesting(true);
        }
        ~ConversionFailure()
        {
            App::Internal::setCompatibilityResultConversionFailureForTesting(false);
        }
    } failure;
    const std::string ownerReadScript = R"PY(
try:
    try:
        _owner785_handle["wait"](10.0)
    except ValueError as exc:
        if "test result conversion failure" not in str(exc):
            raise RuntimeError("unexpected conversion retry error: %s" % exc)
    else:
        raise RuntimeError("expected test conversion failure on first completed owner read")
    result = _owner785_handle["wait"](10.0)
    if not isinstance(result, dict) or not result.get("committed"):
        raise RuntimeError("completed owner receipt retry did not commit: %r" % (result,))
    if _owner785_doc.getObject("QueuedOwnerCompleted") is None:
        raise RuntimeError("queued async mutation did not apply")
    try:
        _owner785_handle["wait"](10.0)
    except RuntimeError as exc:
        if "result already consumed" not in str(exc):
            raise RuntimeError("unexpected post-consume error: %s" % exc)
    else:
        raise RuntimeError("completed owner receipt succeeded twice")
    if len(_owner785_refusals) != 2 or any(
        name != "DocumentWouldBlock" or not ok for name, _, ok in _owner785_refusals
    ):
        raise RuntimeError(
            "expected two DocumentWouldBlock refusals on queued owner wait, got: %r"
            % (_owner785_refusals,)
        )
finally:
    del _owner785_handle, _owner785_cb, _owner785_refusals, _owner785_doc, _owner785_app
)PY";
#else
    const std::string ownerReadScript = R"PY(
try:
    result = _owner785_handle["wait"](10.0)
    if not isinstance(result, dict) or not result.get("committed"):
        raise RuntimeError("completed owner receipt was unavailable: %r" % (result,))
    if _owner785_doc.getObject("QueuedOwnerCompleted") is None:
        raise RuntimeError("queued async mutation did not apply")
    try:
        _owner785_handle["wait"](10.0)
    except RuntimeError as exc:
        if "result already consumed" not in str(exc):
            raise RuntimeError("unexpected post-consume error: %s" % exc)
    else:
        raise RuntimeError("completed owner receipt succeeded twice")
    if len(_owner785_refusals) != 2 or any(
        name != "DocumentWouldBlock" or not ok for name, _, ok in _owner785_refusals
    ):
        raise RuntimeError(
            "expected two DocumentWouldBlock refusals on queued owner wait, got: %r"
            % (_owner785_refusals,)
        )
finally:
    del _owner785_handle, _owner785_cb, _owner785_refusals, _owner785_doc, _owner785_app
)PY";
#endif
    auto ownerObserver = lane->postToOwner([&] {
        Base::Interpreter().runString(ownerReadScript.c_str());
    });
    ASSERT_EQ(ownerObserver.wait_for(10s), std::future_status::ready);
    try {
        ownerObserver.get();
    }
    catch (const Base::Exception& exc) {
        ADD_FAILURE() << exc.what();
    }
}

// N7: cancel while a Python feature holds the GIL must return. The old
// coordinator took the operation lock from this thread and deadlocked.
TEST_F(DocumentExecutionLaneTest, CancelDuringPythonFeatureReturns)
{
    const std::string script = std::string(R"PY(
import FreeCAD as App
doc = App.getDocument(")PY")
        + doc()->getName() + R"PY(")
class Sleeper:
    def execute(self, obj):
        import time
        time.sleep(0.2)
obj = doc.addObject("App::FeaturePython", "CancelSleeper")
obj.Proxy = Sleeper()
obj.touch()
)PY";
    ASSERT_NO_THROW(Base::Interpreter().runString(script.c_str()));

    std::atomic<bool> holdingGil {false};
    std::atomic<bool> cancelNow {false};
    std::atomic<bool> cancelDone {false};
    std::optional<App::DocumentCommandHandle> commandHandle;
    std::thread canceller([&] {
        Base::PyGILStateLocker gil;
        holdingGil.store(true);
        while (!cancelNow.load()) {
            std::this_thread::sleep_for(5ms);
        }
        if (commandHandle) {
            static_cast<void>(commandHandle->cancel("n7-cancel"));
        }
        cancelDone.store(true);
    });

    const auto holdDeadline = std::chrono::steady_clock::now() + 2s;
    while (!holdingGil.load() && std::chrono::steady_clock::now() < holdDeadline) {
        std::this_thread::sleep_for(5ms);
    }
    ASSERT_TRUE(holdingGil.load());

    auto handle = doc()->executionHandle();
    App::DocumentCommand cmd;
    cmd.kind = App::DocumentCommandKind::Recompute;
    cmd.document = handle.identity();
    cmd.recompute = App::DocumentCommandRecomputePayload {};
    cmd.recompute->coalescingKey = "n7-cancel-sleeper";
    cmd.recompute->force = true;
    const auto outcome = handle.trySubmit(std::move(cmd));
    ASSERT_EQ(outcome.result, App::DocumentCommandSubmitResult::Accepted);
    commandHandle.emplace(outcome.commandId, handle.identity());
    std::this_thread::sleep_for(200ms);
    cancelNow.store(true);

    const auto deadline = std::chrono::steady_clock::now() + 2s;
    while (!cancelDone.load() && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(10ms);
    }
    if (cancelDone.load()) {
        canceller.join();
    }
    else {
        canceller.detach();
    }
    EXPECT_TRUE(cancelDone.load()) << "cancel() did not return; coordinator lock deadlock";
    if (cancelDone.load()) {
        ASSERT_TRUE(waitForTerminal(*commandHandle, 5s));
    }
}

TEST_F(DocumentExecutionLaneTest, NonGuiDispatchRechecksRejectionBeforeQueuePush)
{
    auto* lane = doc()->executionLane();
    ASSERT_NE(lane, nullptr);
    ASSERT_FALSE(App::DocumentWouldBlock::isGuiThread());

    struct ShutdownBetweenCheckAndPushCallable
    {
        App::DocumentExecutionLane* lane {nullptr};
        std::shared_ptr<std::atomic<bool>> shutdownTriggered {
            std::make_shared<std::atomic<bool>>(false)
        };
        std::shared_ptr<std::atomic<bool>> invoked {std::make_shared<std::atomic<bool>>(false)};

        explicit ShutdownBetweenCheckAndPushCallable(App::DocumentExecutionLane* laneIn)
            : lane(laneIn)
        {}

        ShutdownBetweenCheckAndPushCallable(const ShutdownBetweenCheckAndPushCallable& other)
            : lane(other.lane)
            , shutdownTriggered(other.shutdownTriggered)
            , invoked(other.invoked)
        {
            shutdownAfterInitialCheck();
        }

        ShutdownBetweenCheckAndPushCallable(ShutdownBetweenCheckAndPushCallable&& other) noexcept
            : lane(other.lane)
            , shutdownTriggered(std::move(other.shutdownTriggered))
            , invoked(std::move(other.invoked))
        {
            shutdownAfterInitialCheck();
        }

        void shutdownAfterInitialCheck() const
        {
            if (lane && !shutdownTriggered->exchange(true, std::memory_order_acq_rel)) {
                lane->requestShutdown("lane shut down between initial check and queue push");
                lane->joinThread();
            }
        }

        void operator()() const
        {
            invoked->store(true, std::memory_order_release);
        }
    };

    ShutdownBetweenCheckAndPushCallable callable(lane);
    EXPECT_THROW(lane->dispatchToOwner(callable), App::DocumentWouldBlock);
    EXPECT_TRUE(callable.shutdownTriggered->load(std::memory_order_acquire));
    EXPECT_FALSE(callable.invoked->load(std::memory_order_acquire));
}

TEST_F(DocumentExecutionLaneTest, DetachedLaneSkipsActiveCommandAfterOwnerDocumentDestroyed)
{
    auto* lane = doc()->executionLane();
    ASSERT_NE(lane, nullptr);
    auto handle = doc()->executionHandle();

    struct GateState
    {
        std::mutex mutex;
        std::condition_variable cv;
        bool ownerInDispatch {false};
        bool releaseOwner {false};
    };
    auto gate = std::make_shared<GateState>();

    auto holdFuture = lane->postToOwner([gate] {
        {
            std::lock_guard lock(gate->mutex);
            gate->ownerInDispatch = true;
        }
        gate->cv.notify_all();
        std::unique_lock lock(gate->mutex);
        gate->cv.wait(lock, [&] { return gate->releaseOwner; });
    });
    {
        std::unique_lock lock(gate->mutex);
        gate->cv.wait(lock, [&] { return gate->ownerInDispatch; });
    }

    const auto outcome = handle.trySubmit(makeRecomputeCommand("active-after-owner-destroyed"));
    ASSERT_EQ(outcome.result, App::DocumentCommandSubmitResult::Accepted);
    App::DocumentCommandHandle commandHandle(outcome.commandId, handle.identity());
    const auto admittedSnapshot = commandHandle.status();
    ASSERT_TRUE(admittedSnapshot.recompute.has_value());
    const auto admissionId = static_cast<App::DocumentRecomputeId>(admittedSnapshot.recompute->id);
    ASSERT_NE(admissionId, 0U);
    ASSERT_FALSE(doc()->recomputeCoordinator().status(admissionId).has_value());

    lane->markOwnerDocumentDestroyed();
    lane->requestShutdown("document closing");

    {
        std::lock_guard lock(gate->mutex);
        gate->releaseOwner = true;
    }
    gate->cv.notify_all();
    holdFuture.get();
    lane->joinThread();

    EXPECT_FALSE(doc()->recomputeCoordinator().status(admissionId).has_value())
        << "detached lane must not submit active recompute to a destroyed Document";
    EXPECT_EQ(commandHandle.status().state, App::DocumentCommandState::Cancelled);
}

TEST_F(DocumentExecutionLaneTest, FailedCloseReceiptSurvivesNotificationObserverException)
{
    auto* document = doc();
    auto execution = document->executionHandle();
    GuiCloseDispatcher dispatcher;
    class ThrowingObserver: public Base::ILogger
    {
    public:
        void sendLog(const std::string&, const std::string& message, Base::LogStyle level,
                     Base::IntendedRecipient, Base::ContentType) override
        {
            if (level == Base::LogStyle::Error
                && message.find("Could not close document") != std::string::npos) {
                ++notifications;
                throw std::runtime_error("close notification observer failure");
            }
        }
        std::atomic_int notifications {0};
    } observer;
    Base::Console().attachObserver(&observer);
    Base::ScopeGuard detach([&] { Base::Console().detachObserver(&observer); });

    for (bool notify : {false, true}) {
        auto close = makeKindCommand(App::DocumentCommandKind::Close);
        close.notifyBeforeClose = notify;
        const auto submitted = execution.trySubmit(std::move(close));
        ASSERT_TRUE(submitted.accepted()) << submitted.diagnostic;
        // Refuse the admitted close when the marshalled callback reaches the GUI.
        App::Document::CloseExclusionScope exclusion(*document);
        ASSERT_TRUE(dispatcher.runOne(tests::scaledTimeout(30s)));
        App::DocumentCommandHandle receipt(submitted.commandId, execution.identity());
        ASSERT_TRUE(waitForTerminal(receipt, 30s));
        EXPECT_EQ(receipt.status().state, App::DocumentCommandState::Failed);
        EXPECT_EQ(observer.notifications.load(), notify ? 1 : 0);
        EXPECT_EQ(App::GetApplication().getDocument(_docName.c_str()), document);
    }
}

TEST_F(DocumentExecutionLaneTest, WriterBlockedCloseReportsFailureAndPublishesReceipt)
{
    auto* document = doc();
    auto execution = document->executionHandle();
    class ThrowingObserver: public Base::ILogger
    {
    public:
        void sendLog(const std::string&, const std::string& message, Base::LogStyle level,
                     Base::IntendedRecipient, Base::ContentType) override
        {
            if (level == Base::LogStyle::Error
                && message.find("Could not close document") != std::string::npos) {
                ++notifications;
                throw std::runtime_error("close notification observer failure");
            }
        }
        std::atomic_int notifications {0};
    } observer;
    Base::Console().attachObserver(&observer);
    Base::ScopeGuard detach([&] { Base::Console().detachObserver(&observer); });

    App::Internal::DocumentExecutionLaneTestAccess::withWriterSpan(*document, [&] {
        for (bool notify : {false, true}) {
            auto close = makeKindCommand(App::DocumentCommandKind::Close);
            close.notifyBeforeClose = notify;
            const auto submitted = execution.trySubmit(std::move(close));
            ASSERT_TRUE(submitted.accepted()) << submitted.diagnostic;
            App::DocumentCommandHandle receipt(submitted.commandId, execution.identity());
            ASSERT_TRUE(waitForTerminal(receipt, tests::scaledTimeout(30s)));
            EXPECT_EQ(receipt.status().state, App::DocumentCommandState::Failed);
            EXPECT_NE(receipt.status().diagnostic.find("writer is active"), std::string::npos);
            EXPECT_EQ(observer.notifications.load(), notify ? 1 : 0);
            EXPECT_EQ(App::GetApplication().getDocument(_docName.c_str()), document);
        }
    });
}

TEST_F(DocumentExecutionLaneTest, GuiCloseDocumentSealsLaneAgainstTrySubmitDuringClose)
{
    const std::string closeDocName = App::GetApplication().getUniqueDocumentName("lane-gui-close-seal");
    auto* closeDoc = App::GetApplication().newDocument(closeDocName.c_str(), "testUser");
    ASSERT_NE(closeDoc, nullptr);
    auto* lane = closeDoc->executionLane();
    ASSERT_NE(lane, nullptr);
    auto handle = closeDoc->executionHandle();
    const auto weakLane = std::weak_ptr<App::DocumentExecutionLane>(
        App::DocumentExecutionLane::find(handle.instanceId())
    );
    ASSERT_FALSE(weakLane.expired());

    bool deleteSignalObserved = false;
    App::DocumentCommandSubmitOutcome submitOutcome;
    fastsignals::scoped_connection connection = App::GetApplication().signalDeleteDocument.connect(
        [&](const App::Document& deletedDoc) {
            if (closeDocName != deletedDoc.getName()) {
                return;
            }
            deleteSignalObserved = true;
            App::DocumentCommand cmd;
            cmd.kind = App::DocumentCommandKind::Recompute;
            cmd.document = handle.identity();
            cmd.recompute = App::DocumentCommandRecomputePayload {};
            cmd.recompute->coalescingKey = "submit-during-gui-close";
            cmd.recompute->force = true;
            submitOutcome = handle.trySubmit(std::move(cmd));
        }
    );

    {
        GuiCloseDispatcher dispatcher;
        ASSERT_TRUE(App::DocumentWouldBlock::isGuiThread());
        ASSERT_TRUE(App::GetApplication().closeDocument(closeDocName.c_str()));
    }
    connection.disconnect();

    EXPECT_TRUE(deleteSignalObserved);
    EXPECT_EQ(submitOutcome.result, App::DocumentCommandSubmitResult::Closed)
        << "trySubmit during Application::closeDocument must be rejected as Closed";
}

TEST_F(DocumentExecutionLaneTest, RecomputeHandleStatusDoesNotTouchCoordinatorAfterOwnerDestroyed)
{
    auto* lane = doc()->executionLane();
    ASSERT_NE(lane, nullptr);

    App::DocumentRecomputeRequest request;
    request.coalescingKey = "direct-coordinator-recompute-after-owner-destroyed";
    const auto recomputeId = doc()->recomputeCoordinator().submit(std::move(request));
    ASSERT_NE(recomputeId, 0U);

    App::RecomputeHandle handle(*doc(), recomputeId);
    ASSERT_EQ(handle.status().state, App::DocumentRecomputeState::Completed);

    lane->markOwnerDocumentDestroyed();

    ASSERT_FALSE(lane->recomputeStatus(recomputeId).has_value());
    const auto afterDestroyed = handle.status();
    EXPECT_EQ(afterDestroyed.state, App::DocumentRecomputeState::Cancelled)
        << "RecomputeHandle::status must not fall back to owner->recomputeCoordinator() "
           "after lane->recomputeStatus() refused because the owner document is destroyed";
}

TEST_F(DocumentExecutionLaneTest, GuiCloseDocumentRefusesWhilePostToOwnerTaskIsExecuting)
{
    const std::string closeDocName = App::GetApplication().getUniqueDocumentName(
        "lane-gui-close-during-post"
    );
    auto* closeDoc = App::GetApplication().newDocument(closeDocName.c_str(), "testUser");
    ASSERT_NE(closeDoc, nullptr);
    auto* lane = closeDoc->executionLane();
    ASSERT_NE(lane, nullptr);

    struct ActivePostGate
    {
        std::mutex mutex;
        std::condition_variable cv;
        bool postExecuting {false};
        bool releasePost {false};
    };
    auto postGate = std::make_shared<ActivePostGate>();

    auto holdFuture = lane->postToOwner([postGate] {
        {
            std::lock_guard lock(postGate->mutex);
            postGate->postExecuting = true;
        }
        postGate->cv.notify_all();
        std::unique_lock lock(postGate->mutex);
        postGate->cv.wait(lock, [&] { return postGate->releasePost; });
    });
    {
        std::unique_lock lock(postGate->mutex);
        postGate->cv.wait(lock, [&] { return postGate->postExecuting; });
    }

    bool closedWhilePostExecuting = false;
    {
        GuiCloseDispatcher dispatcher;
        ASSERT_TRUE(App::DocumentWouldBlock::isGuiThread());
        closedWhilePostExecuting = App::GetApplication().closeDocument(closeDocName.c_str());
    }
    const bool docStillOpenWhileBusy = App::GetApplication().getDocument(closeDocName.c_str())
        == closeDoc;

    {
        std::lock_guard lock(postGate->mutex);
        postGate->releasePost = true;
    }
    postGate->cv.notify_all();
    holdFuture.get();

    EXPECT_FALSE(closedWhilePostExecuting)
        << "GUI closeDocument must not destroy the document and detach the lane while a "
           "postToOwner task is actively executing";
    EXPECT_TRUE(docStillOpenWhileBusy);

    if (App::GetApplication().getDocument(closeDocName.c_str()) != nullptr) {
        GuiCloseDispatcher dispatcher;
        ASSERT_TRUE(App::DocumentWouldBlock::isGuiThread());
        EXPECT_TRUE(App::GetApplication().closeDocument(closeDocName.c_str()));
        EXPECT_EQ(App::GetApplication().getDocument(closeDocName.c_str()), nullptr);
    }
}

TEST_F(DocumentExecutionLaneTest, DrainDispatchQueueSkipsSubsequentTasksAfterReentrantClose)
{
    const std::string closeDocName = App::GetApplication().getUniqueDocumentName(
        "lane-reentrant-close-batch"
    );
    auto* closeDoc = App::GetApplication().newDocument(closeDocName.c_str(), "testUser");
    ASSERT_NE(closeDoc, nullptr);
    auto* lane = closeDoc->executionLane();
    ASSERT_NE(lane, nullptr);
    const auto lanePin = lane->shared_from_this();

    struct BatchBlockerGate
    {
        std::mutex mutex;
        std::condition_variable cv;
        bool blockerEntered {false};
        bool releaseBlocker {false};
    };
    auto batchGate = std::make_shared<BatchBlockerGate>();

    auto blockerFuture = lanePin->postToOwner([batchGate] {
        {
            std::lock_guard lock(batchGate->mutex);
            batchGate->blockerEntered = true;
        }
        batchGate->cv.notify_all();
        std::unique_lock lock(batchGate->mutex);
        batchGate->cv.wait(lock, [&] { return batchGate->releaseBlocker; });
    });
    {
        std::unique_lock lock(batchGate->mutex);
        batchGate->cv.wait(lock, [&] { return batchGate->blockerEntered; });
    }

    auto task1Future = lanePin->postToOwner([closeDocName] {
        return App::GetApplication().closeDocument(closeDocName.c_str());
    });
    std::atomic<bool> task2Ran {false};
    auto task2Future = lanePin->postToOwner([&task2Ran] {
        task2Ran.store(true, std::memory_order_release);
    });
    auto idleFuture = lanePin->postToOwnerWhenIdle([] {});

    {
        std::lock_guard lock(batchGate->mutex);
        batchGate->releaseBlocker = true;
    }
    batchGate->cv.notify_all();

    blockerFuture.get();
    EXPECT_TRUE(task1Future.get());
    bool task2Dropped = false;
    try {
        task2Future.get();
    }
    catch (const std::future_error&) {
        task2Dropped = true;
    }
    lanePin->joinThread();

    EXPECT_FALSE(task2Ran.load(std::memory_order_acquire))
        << "drainDispatchQueue must not execute subsequent queued tasks after a task "
           "closes the owning document";
    EXPECT_TRUE(task2Dropped);
    ASSERT_EQ(idleFuture.wait_for(0ms), std::future_status::ready);
    EXPECT_THROW(idleFuture.get(), std::future_error);
    EXPECT_THROW(static_cast<void>(lanePin->postToOwnerWhenIdle([] {})), App::DocumentWouldBlock);
    EXPECT_EQ(App::GetApplication().getDocument(closeDocName.c_str()), nullptr);
}

TEST_F(DocumentExecutionLaneTest, PumpSnapshotCaptureAndCancelOverlapPreservesLongReason)
{
    _blocking->reset();

    struct OverlapState
    {
        std::thread::id ownerThreadId {};

        // Step 1: cross-thread mutex exclusion probe at the capture critical section.
        // Touched only by the owner thread (iteration 1) and the test thread.
        std::mutex captureMutex;
        std::condition_variable captureCv;
        std::size_t captureProbeCalls {0};
        bool ownerInCaptureSection {false};
        bool releaseCaptureProbe {false};
        bool captureProbeTimedOut {false};

        // Owner-thread-only pump iteration counter (accessed only on ownerThreadId).
        std::size_t preCaptureCalls {0};

        // Step 2 pre-overlap rendezvous: touched by owner (iteration 2, before snapshot
        // read R), test thread (before spawning canceller), and canceller (only BEFORE
        // snapshot write W). Disjoint from postMutex so W -> postMutex cannot create a
        // happens-before edge to R in the unfixed build.
        std::mutex preMutex;
        std::condition_variable preCv;
        std::thread::id cancelThreadId {};
        bool ownerReadyForOverlap {false};
        bool cancelAtMutationHook {false};
        bool cancelReadyForOverlap {false};
        bool preCaptureTimedOut {false};

        // Step 2 post-write gate and Step 3 next-pump pause: touched by canceller ONLY
        // AFTER W, by owner ONLY AFTER R (pre-publish on iteration 2 and pre-capture
        // on iteration 3), and by test thread after spawning canceller.
        std::mutex postMutex;
        std::condition_variable postCv;
        bool ownerAtPublishHook {false};
        bool cancelMutationCompleted {false};
        bool cancelResult {false};
        bool ownerPausedOnNextPump {false};
        bool allowSubsequentPumps {false};
        bool postPublishTimedOut {false};
    };

    static std::mutex activeStateMutex;
    static std::shared_ptr<OverlapState> activeState;

    auto state = std::make_shared<OverlapState>();
    auto* lane = doc()->executionLane();
    ASSERT_NE(lane, nullptr);
    state->ownerThreadId = lane->ownerThreadId();
    ASSERT_NE(std::this_thread::get_id(), state->ownerThreadId);
    {
        std::lock_guard lock(activeStateMutex);
        activeState = state;
    }

    struct CleanupGuard
    {
        std::shared_ptr<OverlapState> state;
        std::shared_ptr<LaneBlockingRecomputeState> blocking;
        std::thread canceller;

        CleanupGuard(std::shared_ptr<OverlapState> overlapState,
                     std::shared_ptr<LaneBlockingRecomputeState> blockingState)
            : state(std::move(overlapState))
            , blocking(std::move(blockingState))
        {}

        CleanupGuard(const CleanupGuard&) = delete;
        CleanupGuard& operator=(const CleanupGuard&) = delete;

        void unblockAll() const
        {
            App::Internal::DocumentExecutionLaneTestAccess::setPrePumpSnapshotCaptureHook(nullptr);
            App::Internal::DocumentExecutionLaneTestAccess::setPumpSnapshotCaptureHook(nullptr);
            App::Internal::DocumentExecutionLaneTestAccess::setPrePublishActiveSnapshotHook(
                nullptr);
            App::Internal::DocumentExecutionLaneTestAccess::setPreCancelSnapshotMutationHook(
                nullptr);
            {
                std::lock_guard lock(activeStateMutex);
                if (activeState == state) {
                    activeState.reset();
                }
            }
            if (state) {
                {
                    std::lock_guard lock(state->captureMutex);
                    state->releaseCaptureProbe = true;
                }
                state->captureCv.notify_all();
                {
                    std::lock_guard lock(state->preMutex);
                    state->cancelReadyForOverlap = true;
                }
                state->preCv.notify_all();
                {
                    std::lock_guard lock(state->postMutex);
                    state->cancelMutationCompleted = true;
                    state->allowSubsequentPumps = true;
                }
                state->postCv.notify_all();
            }
            if (blocking) {
                blocking->release();
            }
        }

        ~CleanupGuard()
        {
            // Release all blocked callbacks and the detached recompute task BEFORE
            // joining canceller so an early ASSERT failure or timeout cannot deadlock.
            unblockAll();
            if (canceller.joinable()) {
                canceller.join();
            }
        }
    } cleanup(state, _blocking);

    App::Internal::DocumentExecutionLaneTestAccess::setPumpSnapshotCaptureHook(+[]() {
        std::shared_ptr<OverlapState> current;
        {
            std::lock_guard lock(activeStateMutex);
            current = activeState;
        }
        if (!current || std::this_thread::get_id() != current->ownerThreadId) {
            return;
        }
        std::unique_lock lock(current->captureMutex);
        ++current->captureProbeCalls;
        if (current->captureProbeCalls == 1) {
            current->ownerInCaptureSection = true;
            current->captureCv.notify_all();
            if (!current->captureCv.wait_for(lock, 5s, [&] {
                    return current->releaseCaptureProbe;
                })) {
                current->captureProbeTimedOut = true;
            }
        }
    });

    App::Internal::DocumentExecutionLaneTestAccess::setPrePumpSnapshotCaptureHook(+[]() {
        std::shared_ptr<OverlapState> current;
        {
            std::lock_guard lock(activeStateMutex);
            current = activeState;
        }
        if (!current || std::this_thread::get_id() != current->ownerThreadId) {
            return;
        }
        const auto call = ++current->preCaptureCalls;
        if (call == 2) {
            std::unique_lock lock(current->preMutex);
            current->ownerReadyForOverlap = true;
            current->preCv.notify_all();
            if (!current->preCv.wait_for(lock, 5s, [&] {
                    return current->cancelReadyForOverlap;
                })) {
                current->preCaptureTimedOut = true;
            }
        }
        else if (call == 3) {
            std::unique_lock lock(current->postMutex);
            current->ownerPausedOnNextPump = true;
            current->postCv.notify_all();
            if (!current->postCv.wait_for(lock, 5s, [&] {
                    return current->allowSubsequentPumps;
                })) {
                current->postPublishTimedOut = true;
            }
        }
    });

    App::Internal::DocumentExecutionLaneTestAccess::setPreCancelSnapshotMutationHook(+[]() {
        std::shared_ptr<OverlapState> current;
        {
            std::lock_guard lock(activeStateMutex);
            current = activeState;
        }
        if (!current) {
            return;
        }
        {
            std::lock_guard lock(current->preMutex);
            if (std::this_thread::get_id() != current->cancelThreadId) {
                return;
            }
            current->cancelAtMutationHook = true;
            current->cancelReadyForOverlap = true;
        }
        current->preCv.notify_all();
    });

    App::Internal::DocumentExecutionLaneTestAccess::setPrePublishActiveSnapshotHook(+[]() {
        std::shared_ptr<OverlapState> current;
        {
            std::lock_guard lock(activeStateMutex);
            current = activeState;
        }
        if (!current || std::this_thread::get_id() != current->ownerThreadId) {
            return;
        }
        if (current->preCaptureCalls == 2) {
            std::unique_lock lock(current->postMutex);
            current->ownerAtPublishHook = true;
            current->postCv.notify_all();
            if (!current->postCv.wait_for(lock, 5s, [&] {
                    return current->cancelMutationCompleted;
                })) {
                current->postPublishTimedOut = true;
            }
        }
    });

    auto handle = doc()->executionHandle();
    const auto outcome = handle.trySubmit(makeLaneBlockingRecomputeCommand());
    ASSERT_EQ(outcome.result, App::DocumentCommandSubmitResult::Accepted);
    ASSERT_TRUE(_blocking->waitUntilStarted(5s));

    // Step 1: Witness from a non-owner thread that DocumentExecutionLane::_mutex
    // is held across pumpActiveRecompute()'s snapshot capture critical section.
    {
        std::unique_lock lock(state->captureMutex);
        ASSERT_TRUE(
            state->captureCv.wait_for(lock, 5s, [&] { return state->ownerInCaptureSection; }));
    }
    bool mutexAcquiredDuringCapture = false;
    for (int attempt = 0; attempt < 64 && !mutexAcquiredDuringCapture; ++attempt) {
        mutexAcquiredDuringCapture =
            App::Internal::DocumentExecutionLaneTestAccess::tryLockMutex(*lane);
    }
    EXPECT_FALSE(mutexAcquiredDuringCapture)
        << "pumpActiveRecompute must hold DocumentExecutionLane::_mutex while capturing "
           "command.snapshot";

    // Disarm the inside-capture hook before releasing iteration 1 so iteration 2's
    // capture/cancel overlap runs without any hook inside the capture section.
    App::Internal::DocumentExecutionLaneTestAccess::setPumpSnapshotCaptureHook(nullptr);
    {
        std::lock_guard lock(state->captureMutex);
        state->releaseCaptureProbe = true;
    }
    state->captureCv.notify_all();

    // Step 2: Pause iteration 2 immediately before snapshot capture (outside _mutex),
    // then run cancelCommand() with a long non-SSO diagnostic on a separate thread.
    // Neither the test thread nor canceller touches preMutex after canceller's
    // pre-mutation release, so in an unfixed build there is no happens-before edge
    // between the owner's snapshot copy and canceller's snapshot mutation under TSAN.
    {
        std::unique_lock lock(state->preMutex);
        ASSERT_TRUE(state->preCv.wait_for(lock, 5s, [&] { return state->ownerReadyForOverlap; }));
    }

    const std::string longCancelReason =
        "cooperative-cancel-during-pump-snapshot-capture:"
        + std::string(192, 'R')
        + ":must-survive-cancellation-merge-and-terminal-completion";
    ASSERT_GT(longCancelReason.size(), 128U);

    App::DocumentCommandHandle commandHandle(outcome.commandId, handle.identity());
    cleanup.canceller = std::thread([state, commandHandle, longCancelReason]() mutable {
        {
            std::lock_guard lock(state->preMutex);
            state->cancelThreadId = std::this_thread::get_id();
        }
        const bool cancelled = commandHandle.cancel(longCancelReason);
        {
            std::lock_guard lock(state->postMutex);
            state->cancelResult = cancelled;
            state->cancelMutationCompleted = true;
        }
        state->postCv.notify_all();
    });

    // Step 3: Wait until canceller has completed its snapshot write and iteration 2
    // has finished publishActiveSnapshot() so iteration 3 is paused after its
    // coordinator poll/status and before it captures or publishes _active->snapshot.
    bool cancelResult = false;
    {
        std::unique_lock lock(state->postMutex);
        ASSERT_TRUE(state->postCv.wait_for(lock, 5s, [&] {
            return state->cancelMutationCompleted && state->ownerPausedOnNextPump;
        }));
        cancelResult = state->cancelResult;
        EXPECT_TRUE(state->ownerAtPublishHook);
        EXPECT_FALSE(state->postPublishTimedOut);
    }
    cleanup.canceller.join();
    {
        std::lock_guard lock(state->captureMutex);
        EXPECT_FALSE(state->captureProbeTimedOut);
    }
    {
        std::lock_guard lock(state->preMutex);
        EXPECT_TRUE(state->cancelAtMutationHook);
        EXPECT_FALSE(state->preCaptureTimedOut);
    }
    EXPECT_TRUE(cancelResult);

    const auto mergedActiveSnapshot = commandHandle.status();
    EXPECT_EQ(mergedActiveSnapshot.state, App::DocumentCommandState::Cancelling);
    EXPECT_EQ(mergedActiveSnapshot.diagnostic, longCancelReason);

    // Step 4: Resume subsequent pumps and release the detached recompute task;
    // verify terminal Cancelled state and long diagnostic survive completion.
    {
        std::lock_guard lock(state->postMutex);
        state->allowSubsequentPumps = true;
    }
    state->postCv.notify_all();
    _blocking->release();

    ASSERT_TRUE(waitForTerminal(commandHandle, 5s));
    const auto terminalSnapshot = commandHandle.status();
    EXPECT_EQ(terminalSnapshot.state, App::DocumentCommandState::Cancelled);
    EXPECT_EQ(terminalSnapshot.diagnostic, longCancelReason);
    ASSERT_TRUE(terminalSnapshot.recompute.has_value());
    EXPECT_EQ(terminalSnapshot.recompute->state, App::DocumentCommandRecomputeState::Cancelled);
    EXPECT_EQ(terminalSnapshot.recompute->diagnostic, longCancelReason);
}

struct LaneOwnerBarrier
{
    struct State
    {
        std::mutex mutex;
        std::condition_variable changed;
        bool entered {false};
        bool released {false};
    };

    std::shared_ptr<State> state {std::make_shared<State>()};
    std::future<void> completion;
    bool completionRetrieved {false};

    explicit LaneOwnerBarrier(
        App::DocumentExecutionLane& lane,
        std::function<void()> afterRelease = {})
    {
        completion = lane.postToOwner([state = state, afterRelease = std::move(afterRelease)] {
            {
                std::unique_lock lock(state->mutex);
                state->entered = true;
                state->changed.notify_all();
                if (!state->changed.wait_for(
                        lock, tests::scaledTimeout(5s), [&] { return state->released; })) {
                    throw std::runtime_error("LaneOwnerBarrier timed out waiting for release");
                }
            }
            if (afterRelease) {
                afterRelease();
            }
        });
        std::unique_lock lock(state->mutex);
        if (!state->changed.wait_for(
                lock, tests::scaledTimeout(5s), [&] { return state->entered; })) {
            lock.unlock();
            release(state);
            throw std::runtime_error("LaneOwnerBarrier owner callback did not start");
        }
    }

    ~LaneOwnerBarrier()
    {
        release(state);
        if (completionRetrieved) {
            return;
        }
        const auto status = completion.wait_for(tests::scaledTimeout(5s));
        EXPECT_EQ(status, std::future_status::ready)
            << "LaneOwnerBarrier owner callback did not finish";
        if (status != std::future_status::ready) {
            return;
        }
        completionRetrieved = true;
        EXPECT_NO_THROW(completion.get()) << "LaneOwnerBarrier owner callback failed";
    }

    static void release(const std::shared_ptr<State>& state)
    {
        std::lock_guard lock(state->mutex);
        state->released = true;
        state->changed.notify_all();
    }

    bool wait()
    {
        if (completion.wait_for(tests::scaledTimeout(5s)) != std::future_status::ready) {
            return false;
        }
        completionRetrieved = true;
        completion.get();
        return true;
    }
};

TEST_F(DocumentExecutionLaneTest, activeTransactionSelectionSwitchKeepsSelectedIdentity)
{
    auto& application = App::GetApplication();
    auto* selected = doc();
    auto* lane = selected->executionLane();
    ASSERT_NE(lane, nullptr);
    App::DocumentInitFlags flags;
    flags.createView = false;
    const std::string otherName =
        application.getUniqueDocumentName("lane-active-transaction-other");
    auto* other = application.newDocument(otherName.c_str(), "testUser", flags);
    ASSERT_NE(other, nullptr);
    int transactionId = App::NullTransaction;
    Base::ScopeGuard cleanup([&] {
        static_cast<void>(application.closeDocument(otherName.c_str()));
    });
    application.setActiveDocument(selected);
    auto gate = App::propertyLinkLifetimeGate(selected->collaborationService()).lock();
    ASSERT_TRUE(gate);
    struct SwitchState
    {
        std::size_t activeAccesses {0};
        App::Document* activeAfterSwitch {nullptr};
    };
    auto state = std::make_shared<SwitchState>();
    auto barrier = LaneOwnerBarrier(*lane);
    {
        GuiCloseDispatcher dispatcher(true);
        std::jthread notifier([state, barrierState = barrier.state, gate, other] {
            App::MainThreadSignalConfig::invoke(
                [state, barrierState, gate, other] {
                    {
                        std::lock_guard gateLock(gate->mutex);
                        state->activeAccesses = gate->activeAccesses;
                    }
                    auto& app = App::GetApplication();
                    app.setActiveDocument(other);
                    state->activeAfterSwitch = app.getActiveDocument();
                    LaneOwnerBarrier::release(barrierState);
                },
                false);
        });
        notifier.join();
        transactionId = application.setActiveTransaction(
            App::TransactionName {.name = "selected before switch", .temporary = false});
    }
    LaneOwnerBarrier::release(barrier.state);
    ASSERT_TRUE(barrier.wait());
    EXPECT_NE(transactionId, App::NullTransaction);
    EXPECT_EQ(state->activeAccesses, 0u);
    EXPECT_EQ(state->activeAfterSwitch, other);
    EXPECT_EQ(application.transactionInitiator(transactionId), selected);
    EXPECT_EQ(selected->getBookedTransactionID(), transactionId);
    EXPECT_EQ(other->getBookedTransactionID(), App::NullTransaction);
    if (transactionId != App::NullTransaction
        && application.transactionIsActive(transactionId)) {
        EXPECT_TRUE(application.abortTransaction(transactionId));
    }
}

TEST_F(DocumentExecutionLaneTest, activeTransactionStaleSelectionFailsClosedDuringDispatch)
{
    auto& application = App::GetApplication();
    auto* selected = doc();
    auto* lane = selected->executionLane();
    ASSERT_NE(lane, nullptr);
    application.setActiveDocument(selected);
    const auto selectedIdentity = selected->collaborationIdentity();
    auto selectedHandle =
        App::Internal::DocumentLifetimeHandle::lookup(application, selected->getName());
    ASSERT_TRUE(selectedHandle);
    auto gate = App::propertyLinkLifetimeGate(selected->collaborationService()).lock();
    ASSERT_TRUE(gate);
    struct IdentityState
    {
        std::size_t activeAccesses {1};
        std::optional<App::DocumentIdentity> advanced;
    };
    auto state = std::make_shared<IdentityState>();
    auto barrier = LaneOwnerBarrier(*lane, [state, handle = *selectedHandle] {
        auto admission = handle.admit();
        if (!admission) {
            return;
        }
        state->advanced = App::GetApplication().advanceDocumentCollaborationEpoch(
            *admission->document(),
            App::RecoverySnapshotSaveOptions {},
            "active transaction identity change");
    });
    int transactionId = App::NullTransaction;
    {
        GuiCloseDispatcher dispatcher(true);
        std::jthread notifier([state, barrierState = barrier.state, gate] {
            App::MainThreadSignalConfig::invoke(
                [state, barrierState, gate] {
                    {
                        std::lock_guard gateLock(gate->mutex);
                        state->activeAccesses = gate->activeAccesses;
                    }
                    LaneOwnerBarrier::release(barrierState);
                },
                false);
        });
        notifier.join();
        transactionId = application.setActiveTransaction(
            App::TransactionName {.name = "stale selected identity", .temporary = false});
        EXPECT_EQ(transactionId, App::NullTransaction);
    }
    LaneOwnerBarrier::release(barrier.state);
    ASSERT_TRUE(barrier.wait());
    ASSERT_TRUE(state->advanced.has_value());
    EXPECT_EQ(state->advanced->instanceId, selectedIdentity.instanceId);
    EXPECT_NE(state->advanced->lifecycleEpoch, selectedIdentity.lifecycleEpoch);
    EXPECT_EQ(state->activeAccesses, 0u);
    EXPECT_EQ(selected->getBookedTransactionID(), App::NullTransaction);
    if (const int booked = selected->getBookedTransactionID();
        booked != App::NullTransaction) {
        EXPECT_TRUE(application.abortTransaction(booked));
    }
}

TEST_F(DocumentExecutionLaneTest, activeTransactionClosingSelectionFailsClosedDuringDispatch)
{
    auto& application = App::GetApplication();
    auto* selected = doc();
    auto* lane = selected->executionLane();
    ASSERT_NE(lane, nullptr);
    application.setActiveDocument(selected);
    auto gate = App::propertyLinkLifetimeGate(selected->collaborationService()).lock();
    ASSERT_TRUE(gate);
    auto barrier = LaneOwnerBarrier(*lane, [gate] {
        std::lock_guard lock(gate->mutex);
        gate->sealed = true;
        gate->changed.notify_all();
    });
    int transactionId = App::NullTransaction;
    {
        GuiCloseDispatcher dispatcher(true);
        std::jthread notifier([barrierState = barrier.state] {
            App::MainThreadSignalConfig::invoke(
                [barrierState] { LaneOwnerBarrier::release(barrierState); },
                false);
        });
        notifier.join();
        transactionId = application.setActiveTransaction(
            App::TransactionName {.name = "closing selected identity", .temporary = false});
        EXPECT_EQ(transactionId, App::NullTransaction);
    }
    LaneOwnerBarrier::release(barrier.state);
    ASSERT_TRUE(barrier.wait());
    {
        std::lock_guard lock(gate->mutex);
        gate->sealed = false;
        gate->changed.notify_all();
    }
    if (transactionId != App::NullTransaction) {
        EXPECT_TRUE(application.abortTransaction(transactionId));
    }
    EXPECT_EQ(selected->getBookedTransactionID(), App::NullTransaction);
}

}  // namespace

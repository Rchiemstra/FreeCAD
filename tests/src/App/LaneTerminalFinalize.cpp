// SPDX-License-Identifier: LGPL-2.1-or-later

// Lane and handle recomputes publish the same terminal notifications.
// The lane cases are the unskipped FIX-LANE-TERMINAL-FINALIZE contracts from
// tests/src/App/RecomputePublicationContracts.cpp on feat/parallel-recompute-m0.

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <App/Application.h>
#include <App/Document.h>
#include <App/DocumentCollaborationService.h>
#include <App/DocumentCommand.h>
#include <App/DocumentCommandHandle.h>
#include <App/DocumentExecutionLane.h>
#include <App/DocumentObject.h>
#include <App/DocumentPresentationBoundary.h>
#include <App/DocumentRecomputeCoordinator.h>
#include <App/DocumentWouldBlock.h>
#include <App/FeatureTest.h>
#include <App/RecomputeHandle.h>
#include <Base/Parameter.h>
#include <fastsignals/connection.h>

#include <src/App/InitApplication.h>

#include "DocumentRecomputeTeardownTestAccess.h"

using namespace App;

namespace {

constexpr auto kTimeout = std::chrono::seconds(30);
// Cleanup waits use their own budget. When it expires the guard reports and
// returns while the lane may still be inside a callback, so that callback's
// state has to outlive this stack frame.
constexpr auto kCleanupTimeout = kTimeout;

struct FineGrainedPreference
{
    Base::Reference<ParameterGrp> group;
    bool previous {false};

    explicit FineGrainedPreference(bool enabled)
        : group(GetApplication().GetParameterGroupByPath(
            "User parameter:BaseApp/Preferences/Document"))
        , previous(group->GetBool("FineGrainedRecompute", true))
    {
        group->SetBool("FineGrainedRecompute", enabled);
    }

    ~FineGrainedPreference()
    {
        group->SetBool("FineGrainedRecompute", previous);
    }
};

std::string objectName(const DocumentObject& object)
{
    const char* name = object.getNameInDocument();
    return name ? name : std::string(object.getTypeId().getName());
}

std::string joinTrace(const std::vector<std::string>& trace)
{
    std::string text;
    for (const auto& event : trace) {
        text += event;
        text += '\n';
    }
    return text;
}

std::vector<std::size_t> positions(const std::vector<std::string>& trace, const std::string& event)
{
    std::vector<std::size_t> found;
    for (std::size_t index = 0; index < trace.size(); ++index) {
        if (trace[index] == event) {
            found.push_back(index);
        }
    }
    return found;
}

void expectBefore(const std::vector<std::string>& trace,
                  const std::string& earlier,
                  const std::string& later)
{
    const auto earlierHits = positions(trace, earlier);
    const auto laterHits = positions(trace, later);
    ASSERT_FALSE(earlierHits.empty()) << earlier << "\n" << joinTrace(trace);
    ASSERT_FALSE(laterHits.empty()) << later << "\n" << joinTrace(trace);
    EXPECT_LT(earlierHits.front(), laterHits.front()) << joinTrace(trace);
}

class SignalTrace
{
public:
    // Slots capture this, not the SignalTrace. A cleanup timeout destroys the
    // trace while an in-flight slot may still append.
    std::shared_ptr<std::vector<std::string>> storage {
        std::make_shared<std::vector<std::string>>()};
    std::vector<std::string>& events {*storage};

    void watch(Document& document)
    {
        auto trace = storage;
        connections.emplace_back(document.signalRecomputedObject.connect(
            [trace](const DocumentObject& object) {
                trace->push_back("recomputedObject:" + objectName(object));
            }));
        connections.emplace_back(document.signalRecomputed.connect(
            [trace](const Document&, const std::vector<DocumentObject*>& objects) {
                std::string line = "recomputed:";
                for (std::size_t index = 0; index < objects.size(); ++index) {
                    if (index != 0) {
                        line += ",";
                    }
                    line += objects[index] ? objectName(*objects[index]) : "?";
                }
                trace->push_back(std::move(line));
            }));
        connections.emplace_back(document.signalBecameStable.connect(
            [trace](const Document&) { trace->emplace_back("becameStable"); }));
    }

private:
    // Disconnects in this destructor. The slot's shared_ptr keeps storage alive
    // for a callback that has already been copied onto the lane thread.
    std::vector<::fastsignals::scoped_connection> connections;
};

const DocumentRecomputeFeatureSnapshot& featureNode(const DocumentRecomputeSnapshot& snapshot,
                                                     const char* name)
{
    const auto found = std::find_if(
        snapshot.features.begin(), snapshot.features.end(), [&](const auto& feature) {
            return feature.featureId == name;
        });
    if (found == snapshot.features.end()) {
        throw std::runtime_error(std::string("recompute snapshot omitted ") + name);
    }
    return *found;
}

struct PresentationState
{
    std::atomic<int> calls {0};
    std::shared_ptr<std::vector<std::string>> trace;
    std::shared_ptr<std::atomic<int>> publishedCalls;
    bool fail {false};
};

struct PresentationSlot
{
    std::mutex mutex;
    std::shared_ptr<PresentationState> state;
};

PresentationSlot& presentationSlot()
{
    // Process lifetime: the installed hook must not be destroyed while the
    // lane thread is inside it. The slot's shared state is what comes and goes.
    static auto* slot = new PresentationSlot();
    return *slot;
}

void presentationTrampoline(Document&)
{
    std::shared_ptr<PresentationState> state;
    {
        std::lock_guard<std::mutex> lock(presentationSlot().mutex);
        state = presentationSlot().state;
    }
    if (!state) {
        return;
    }
    state->calls.fetch_add(1, std::memory_order_relaxed);
    if (state->publishedCalls) {
        state->publishedCalls->fetch_add(1, std::memory_order_release);
    }
    if (state->trace) {
        state->trace->emplace_back("presentation");
    }
    if (state->fail) {
        throw std::runtime_error("test presentation finalization failure");
    }
}

void clearPresentationHook()
{
    setDocumentPresentationBoundaryCallback(nullptr);
    std::lock_guard<std::mutex> lock(presentationSlot().mutex);
    presentationSlot().state.reset();
}

class PresentationProbe
{
public:
    explicit PresentationProbe(std::shared_ptr<std::vector<std::string>> trace,
                               std::shared_ptr<std::atomic<int>> publishedCalls = nullptr,
                               bool fail = false)
        : _state(std::make_shared<PresentationState>())
    {
        _state->trace = std::move(trace);
        _state->publishedCalls = std::move(publishedCalls);
        _state->fail = fail;
        {
            std::lock_guard<std::mutex> lock(presentationSlot().mutex);
            presentationSlot().state = _state;
        }
        setDocumentPresentationBoundaryCallback(&presentationTrampoline);
    }

    ~PresentationProbe()
    {
        // Drop the shared state. An in-flight trampoline already holds its own
        // copy. The function object stays installed until the lane thread has
        // been joined; replacing it from this destructor races that call.
        std::lock_guard<std::mutex> lock(presentationSlot().mutex);
        if (presentationSlot().state == _state) {
            presentationSlot().state.reset();
        }
    }

    PresentationProbe(const PresentationProbe&) = delete;
    PresentationProbe& operator=(const PresentationProbe&) = delete;

    int calls() const
    {
        return _state->calls.load(std::memory_order_acquire);
    }

private:
    std::shared_ptr<PresentationState> _state;
};

struct CancelRendezvous
{
    std::mutex mutex;
    std::condition_variable ready;
    bool observed {false};
    bool released {false};
    bool abort {false};
    std::string timeout;

    void waitForPublication(const DocumentObject& object, const Property& property)
    {
        const char* name = object.getNameInDocument();
        if (!name || std::string(name) != "A" || std::string(property.getName()) != "ExecCount") {
            return;
        }
        std::unique_lock<std::mutex> lock(mutex);
        if (observed) {
            return;
        }
        observed = true;
        ready.notify_all();
        if (!ready.wait_for(lock, kTimeout, [&] { return released || abort; })) {
            if (timeout.empty()) {
                timeout = "cancel handshake timed out after 30s waiting for cancel() to release "
                          "the ExecCount observer";
            }
        }
    }
};

struct JoinCanceller
{
    std::thread thread;
    std::shared_ptr<CancelRendezvous> gate;

    JoinCanceller(std::thread threadIn, std::shared_ptr<CancelRendezvous> gateIn)
        : thread(std::move(threadIn))
        , gate(std::move(gateIn))
    {}

    ~JoinCanceller()
    {
        if (gate) {
            std::lock_guard<std::mutex> lock(gate->mutex);
            gate->abort = true;
            gate->released = true;
            gate->ready.notify_all();
        }
        if (thread.joinable()) {
            thread.join();
        }
    }

    JoinCanceller(const JoinCanceller&) = delete;
    JoinCanceller& operator=(const JoinCanceller&) = delete;
};

template<typename WaitFn, typename CancelFn>
void rendezvousCancel(Document& document, WaitFn&& waitFn, CancelFn&& cancelFn)
{
    auto gate = std::make_shared<CancelRendezvous>();
    ::fastsignals::scoped_connection connection = document.signalChangedObject.connect(
        [gate](const DocumentObject& object, const Property& property) {
            gate->waitForPublication(object, property);
        });
    JoinCanceller joiner {
        std::thread([gate, cancelFn = std::forward<CancelFn>(cancelFn)]() mutable {
            bool shouldCancel = false;
            {
                std::unique_lock<std::mutex> lock(gate->mutex);
                if (!gate->ready.wait_for(lock, kTimeout, [&] {
                        return gate->observed || gate->abort;
                    })) {
                    if (gate->timeout.empty()) {
                        gate->timeout =
                            "cancel handshake timed out after 30s waiting for A's ExecCount "
                            "publication";
                    }
                }
                else if (gate->observed && !gate->abort) {
                    shouldCancel = true;
                }
            }
            if (shouldCancel) {
                try {
                    std::forward<CancelFn>(cancelFn)();
                }
                catch (...) {
                    gate->timeout = "cancel() raised";
                }
            }
            std::lock_guard<std::mutex> lock(gate->mutex);
            gate->released = true;
            gate->ready.notify_all();
        }),
        gate};
    std::forward<WaitFn>(waitFn)();
    ASSERT_TRUE(gate->timeout.empty()) << gate->timeout;
    static_cast<void>(connection);
    static_cast<void>(joiner);
}

DocumentCommandHandle submitLaneRecompute(Document& document, const char* key)
{
    auto execution = document.executionHandle();
    DocumentCommand command;
    command.kind = DocumentCommandKind::Recompute;
    command.document = execution.identity();
    command.recompute = DocumentCommandRecomputePayload {};
    command.recompute->coalescingKey = key;
    const auto outcome = execution.trySubmit(std::move(command));
    if (outcome.result != DocumentCommandSubmitResult::Accepted) {
        throw std::runtime_error(std::string("lane recompute was not accepted: ")
                                 + outcome.diagnostic);
    }
    return DocumentCommandHandle(outcome.commandId, execution.identity());
}

DocumentCommandSnapshot waitForLaneCommand(DocumentCommandHandle& handle)
{
    const auto deadline = std::chrono::steady_clock::now() + kTimeout;
    auto snapshot = handle.status();
    while (!snapshot.terminal()) {
        if (std::chrono::steady_clock::now() >= deadline) {
            throw std::runtime_error(std::string("lane recompute timed out in state ")
                                     + documentCommandStateName(snapshot.state) + ": "
                                     + snapshot.diagnostic);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        snapshot = handle.status();
    }
    return snapshot;
}

// Samples command status from another thread and from inside signalRecomputed.
// The signal check is the deterministic ordering probe: it runs before
// completeActiveCommand, so a terminal status there means publication raced
// ahead of finalization.
//
// The signal slot captures state, not the TerminalWitness. Cleanup can destroy
// the witness while that slot is still on the lane thread.
struct WitnessState
{
    std::shared_ptr<std::atomic<int>> presentationCallsShared {
        std::make_shared<std::atomic<int>>(0)};
    std::atomic<int>& presentationCalls {*presentationCallsShared};
    std::atomic<int> recomputedCount {0};
    std::atomic<bool> commandTerminalDuringSignal {false};
    std::atomic<bool> recomputeTerminalDuringSignal {false};
    std::atomic<bool> coordinatorTerminalDuringSignal {false};
    std::atomic<bool> ownerWaitRefused {false};
    bool resubmit {false};
    bool resubmitAttempted {false};
    DocumentCommandSubmitResult resubmitRecompute {DocumentCommandSubmitResult::Closed};
    DocumentCommandSubmitResult resubmitClose {DocumentCommandSubmitResult::Closed};
    int callsAtTerminal {-1};
    int recomputedAtTerminal {-1};
    bool sawTerminal {false};
    std::mutex mutex;
    std::condition_variable published;
    bool ready {false};
    DocumentCommandHandle command;
    std::atomic<bool> stop {false};

    void bind(DocumentCommandHandle bound)
    {
        {
            std::lock_guard<std::mutex> lock(mutex);
            command = std::move(bound);
            ready = true;
        }
        published.notify_all();
    }

    DocumentCommandHandle waitForCommand()
    {
        std::unique_lock<std::mutex> lock(mutex);
        if (!published.wait_for(lock, kTimeout, [&] { return ready; })) {
            return {};
        }
        return command;
    }

    void onRecomputed(Document& document)
    {
        DocumentCommandHandle local = waitForCommand();
        const auto snapshot = local.status();
        if (snapshot.recompute) {
            RecomputeHandle coordinator(document, snapshot.recompute->id);
            coordinatorTerminalDuringSignal.store(
                coordinator.status().terminal(), std::memory_order_release);
            RecomputeHandle recompute(
                document, RecomputeCommandHandle(local, snapshot.recompute->id));
            const bool statusTerminal = recompute.status().terminal();
            const bool pollTerminal = recompute.poll();
            const bool waitTerminal = recompute.wait(std::chrono::milliseconds(0)).terminal();
            recomputeTerminalDuringSignal.store(
                statusTerminal || pollTerminal || waitTerminal, std::memory_order_release);
            try {
                static_cast<void>(recompute.wait(std::chrono::milliseconds(1)));
            }
            catch (const DocumentWouldBlock&) {
                ownerWaitRefused.store(true, std::memory_order_release);
            }
        }
        if (resubmit && !resubmitAttempted) {
            resubmitAttempted = true;
            auto execution = document.executionHandle();
            DocumentCommand again;
            again.kind = DocumentCommandKind::Recompute;
            again.document = execution.identity();
            again.recompute = DocumentCommandRecomputePayload {};
            again.recompute->coalescingKey = "lane-reenter-from-signal";
            resubmitRecompute = execution.trySubmit(std::move(again)).result;

            DocumentCommand closeCommand;
            closeCommand.kind = DocumentCommandKind::Close;
            closeCommand.document = execution.identity();
            resubmitClose = execution.trySubmit(std::move(closeCommand)).result;
        }
        if (local.valid() && local.status().terminal()) {
            commandTerminalDuringSignal.store(true, std::memory_order_release);
        }
        recomputedCount.fetch_add(1, std::memory_order_release);
    }

    void watch()
    {
        const auto deadline = std::chrono::steady_clock::now() + kTimeout;
        const auto local = waitForCommand();
        while (!stop.load(std::memory_order_acquire)
               && std::chrono::steady_clock::now() < deadline) {
            if (local.valid() && local.status().terminal()) {
                callsAtTerminal = presentationCalls.load(std::memory_order_acquire);
                recomputedAtTerminal = recomputedCount.load(std::memory_order_acquire);
                sawTerminal = true;
                return;
            }
            std::this_thread::yield();
        }
    }
};

class TerminalWitness
{
public:
    std::shared_ptr<WitnessState> state {std::make_shared<WitnessState>()};
    std::atomic<int>& presentationCalls {state->presentationCalls};
    std::atomic<int>& recomputedCount {state->recomputedCount};
    std::atomic<bool>& commandTerminalDuringSignal {state->commandTerminalDuringSignal};
    bool& resubmit {state->resubmit};
    bool& resubmitAttempted {state->resubmitAttempted};
    DocumentCommandSubmitResult& resubmitRecompute {state->resubmitRecompute};
    DocumentCommandSubmitResult& resubmitClose {state->resubmitClose};
    int& callsAtTerminal {state->callsAtTerminal};
    int& recomputedAtTerminal {state->recomputedAtTerminal};
    bool& sawTerminal {state->sawTerminal};

    void start()
    {
        auto watched = state;
        watcher = std::thread([watched] { watched->watch(); });
    }

    void bind(DocumentCommandHandle bound)
    {
        state->bind(std::move(bound));
    }

    void join()
    {
        if (watcher.joinable()) {
            watcher.join();
        }
    }

    ~TerminalWitness()
    {
        state->stop.store(true, std::memory_order_release);
        {
            std::lock_guard<std::mutex> lock(state->mutex);
            state->ready = true;
        }
        state->published.notify_all();
        join();
    }

    TerminalWitness(const TerminalWitness&) = delete;
    TerminalWitness& operator=(const TerminalWitness&) = delete;
    TerminalWitness() = default;

private:
    std::thread watcher;
};

// Reports and returns when the cleanup budget expires. Callers must already
// have given every callback its own shared state: this does not keep waiting
// until those callbacks have left the stack frame.
void drainLaneCommand(DocumentCommandHandle command, const char* what)
{
    if (!command.valid()) {
        return;
    }
    try {
        const auto deadline = std::chrono::steady_clock::now() + kCleanupTimeout;
        auto snapshot = command.status();
        while (!snapshot.terminal()) {
            if (std::chrono::steady_clock::now() >= deadline) {
                ADD_FAILURE() << what << " timed out in state "
                              << documentCommandStateName(snapshot.state) << ": "
                              << snapshot.diagnostic;
                return;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            snapshot = command.status();
        }
    }
    catch (const std::exception& exception) {
        ADD_FAILURE() << what << " failed: " << exception.what();
    }
    catch (...) {
        ADD_FAILURE() << what << " failed with an unknown exception";
    }
}

struct CommandDrain
{
    DocumentCommandHandle command;

    ~CommandDrain()
    {
        drainLaneCommand(command, "lane command cleanup");
    }
};

void expectSynchronizedTerminal(const TerminalWitness& witness)
{
    EXPECT_FALSE(witness.commandTerminalDuringSignal.load(std::memory_order_acquire))
        << "command status was already terminal inside signalRecomputed";
    EXPECT_FALSE(witness.state->recomputeTerminalDuringSignal.load(std::memory_order_acquire))
        << "recompute facade was already terminal inside signalRecomputed";
    EXPECT_TRUE(witness.state->coordinatorTerminalDuringSignal.load(std::memory_order_acquire))
        << "probe did not observe the computation-complete, command-active window";
    EXPECT_TRUE(witness.state->ownerWaitRefused.load(std::memory_order_acquire));
    EXPECT_TRUE(witness.sawTerminal);
    EXPECT_EQ(witness.callsAtTerminal, 1);
    EXPECT_EQ(witness.recomputedAtTerminal, 1);
}

void expectFailureFinalization(const SignalTrace& trace, int presentationCalls)
{
    EXPECT_EQ(presentationCalls, 1);
    EXPECT_EQ(positions(trace.events, "presentation").size(), 1U) << joinTrace(trace.events);
    EXPECT_EQ(positions(trace.events, "recomputedObject:Keep").size(), 1U) << joinTrace(trace.events);
    EXPECT_EQ(positions(trace.events, "recomputedObject:Other").size(), 1U)
        << joinTrace(trace.events);
    EXPECT_EQ(positions(trace.events, "recomputedObject:Bad").size(), 0U) << joinTrace(trace.events);
    EXPECT_EQ(positions(trace.events, "recomputedObject:Down").size(), 0U) << joinTrace(trace.events);
    EXPECT_EQ(positions(trace.events, "recomputed:Bad,Down,Keep,Other").size(), 1U)
        << joinTrace(trace.events);
    EXPECT_TRUE(positions(trace.events, "becameStable").empty()) << joinTrace(trace.events);
    expectBefore(trace.events, "recomputedObject:Keep", "recomputedObject:Other");
    expectBefore(trace.events, "recomputedObject:Other", "presentation");
    expectBefore(trace.events, "presentation", "recomputed:Bad,Down,Keep,Other");
}

void expectCancelFinalization(const SignalTrace& trace, int presentationCalls)
{
    EXPECT_EQ(presentationCalls, 1);
    EXPECT_EQ(positions(trace.events, "presentation").size(), 1U) << joinTrace(trace.events);
    EXPECT_EQ(positions(trace.events, "recomputedObject:A").size(), 1U) << joinTrace(trace.events);
    EXPECT_EQ(positions(trace.events, "recomputedObject:B").size(), 0U) << joinTrace(trace.events);
    EXPECT_EQ(positions(trace.events, "recomputed:A,B").size(), 1U) << joinTrace(trace.events);
    EXPECT_TRUE(positions(trace.events, "becameStable").empty()) << joinTrace(trace.events);
    expectBefore(trace.events, "recomputedObject:A", "presentation");
    expectBefore(trace.events, "presentation", "recomputed:A,B");
}

DocumentCommandSnapshot runLaneCancel(Document& document,
                                       const char* key,
                                       TerminalWitness* witness)
{
    auto gate = std::make_shared<CancelRendezvous>();
    ::fastsignals::scoped_connection connection = document.signalChangedObject.connect(
        [gate](const DocumentObject& object, const Property& property) {
            gate->waitForPublication(object, property);
        });
    // The handle is declared first so ~Release runs while it is still alive.
    // Release owns a shared gate and a command copy. A cleanup timeout reports
    // and returns; the slot captured the gate shared_ptr, so the frame can go.
    DocumentCommandHandle command;
    struct Release
    {
        std::shared_ptr<CancelRendezvous> gate;
        DocumentCommandHandle command;

        ~Release()
        {
            if (gate) {
                std::lock_guard<std::mutex> lock(gate->mutex);
                gate->released = true;
                gate->abort = true;
                gate->ready.notify_all();
            }
            drainLaneCommand(command, "lane cancel cleanup");
        }
    } release {gate, {}};
    command = submitLaneRecompute(document, key);
    release.command = command;
    if (witness) {
        witness->bind(command);
    }
    {
        std::unique_lock<std::mutex> lock(gate->mutex);
        if (!gate->ready.wait_for(lock, kTimeout, [&] { return gate->observed || gate->abort; })) {
            if (gate->timeout.empty()) {
                gate->timeout =
                    "cancel handshake timed out after 30s waiting for A's ExecCount publication";
            }
        }
    }
    if (!gate->timeout.empty()) {
        throw std::runtime_error(gate->timeout);
    }
    const auto admitted = command.status();
    if (!admitted.recompute) {
        throw std::runtime_error("lane cancel command has no recompute observation");
    }
    RecomputeHandle recompute(
        document, RecomputeCommandHandle(command, admitted.recompute->id));
    EXPECT_FALSE(recompute.wait(std::chrono::milliseconds(1)).terminal());
    {
        MainThreadSignalConfig::BlockingInvokeScope blocked;
        EXPECT_THROW(static_cast<void>(recompute.wait(kTimeout)), DocumentWouldBlock);
    }
    if (!recompute.cancel("cancelled mid-way")) {
        throw std::runtime_error("lane cancel() returned false");
    }
    {
        std::lock_guard<std::mutex> lock(gate->mutex);
        gate->released = true;
        gate->ready.notify_all();
    }
    auto snapshot = waitForLaneCommand(command);
    if (!gate->timeout.empty()) {
        throw std::runtime_error(gate->timeout);
    }
    static_cast<void>(connection);
    return snapshot;
}

#if defined(FREECAD_DOCUMENTFILEWRITER_TEST_API)
// Marks the test thread as the GUI/main thread so Application::closeDocument()
// takes its GUI fast path instead of waiting for admitted lifetime accesses.
class ScopedGuiMainThread
{
public:
    ScopedGuiMainThread()
    {
        mainThread() = std::this_thread::get_id();
        MainThreadSignalConfig::setHooks(&isMain, &invoke);
        MainThreadSignalConfig::setServiceHook(&service);
    }

    ~ScopedGuiMainThread()
    {
        MainThreadSignalConfig::setServiceHook(nullptr);
        MainThreadSignalConfig::setHooks(nullptr, nullptr);
        mainThread() = std::thread::id {};
    }

    ScopedGuiMainThread(const ScopedGuiMainThread&) = delete;
    ScopedGuiMainThread& operator=(const ScopedGuiMainThread&) = delete;

private:
    static std::thread::id& mainThread()
    {
        static std::thread::id id;
        return id;
    }

    static bool isMain()
    {
        return std::this_thread::get_id() == mainThread();
    }

    static void invoke(std::function<void()>&& callback, bool)
    {
        callback();
    }

    static void service(std::chrono::milliseconds)
    {}
};

// Marshals blocking invoke() calls onto the test thread so the lane Close
// command executes Application::closeDocument() on the GUI fast path.
class TestGuiDispatcher
{
public:
    TestGuiDispatcher()
        : _state(std::make_shared<State>())
    {
        {
            std::lock_guard lock(ActiveMutex);
            Active = _state;
        }
        MainThreadSignalConfig::setHooks(&isMain, &invoke);
    }

    ~TestGuiDispatcher()
    {
        MainThreadSignalConfig::setHooks(nullptr, nullptr);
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

    TestGuiDispatcher(const TestGuiDispatcher&) = delete;
    TestGuiDispatcher& operator=(const TestGuiDispatcher&) = delete;

    bool runOne(std::chrono::milliseconds timeout)
    {
        std::shared_ptr<Task> task;
        {
            std::unique_lock lock(_state->mutex);
            if (!_state->changed
                     .wait_for(lock, timeout, [&] {
                         return _state->stopped || !_state->tasks.empty();
                     })
                || _state->stopped) {
                return false;
            }
            task = std::move(_state->tasks.front());
            _state->tasks.pop_front();
        }
        struct Completion
        {
            std::shared_ptr<Task> task;
            ~Completion()
            {
                task->finish();
            }
        } completion {task};
        task->callback();
        return true;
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

    static inline std::mutex ActiveMutex;
    static inline std::shared_ptr<State> Active;
    const std::shared_ptr<State> _state;
};

struct TeardownPauseState
{
    const Document* target {nullptr};
    std::mutex mutex;
    std::condition_variable changed;
    bool captured {false};
    bool released {false};
    bool timedOut {false};
};

struct TeardownPauseSlot
{
    std::mutex mutex;
    std::shared_ptr<TeardownPauseState> state;
};

TeardownPauseSlot& teardownPauseSlot()
{
    static auto* slot = new TeardownPauseSlot();
    return *slot;
}

void teardownPauseTrampoline(const Document& document)
{
    std::shared_ptr<TeardownPauseState> state;
    {
        std::lock_guard<std::mutex> lock(teardownPauseSlot().mutex);
        state = teardownPauseSlot().state;
    }
    if (!state || state->target != &document) {
        return;
    }
    std::unique_lock<std::mutex> lock(state->mutex);
    if (state->captured) {
        return;
    }
    state->captured = true;
    state->changed.notify_all();
    if (!state->changed.wait_for(lock, kTimeout, [&] { return state->released; })) {
        state->timedOut = true;
    }
}

class ScopedTeardownCapturePause
{
public:
    explicit ScopedTeardownCapturePause(const Document& target)
        : _state(std::make_shared<TeardownPauseState>())
    {
        _state->target = &target;
        {
            std::lock_guard<std::mutex> lock(teardownPauseSlot().mutex);
            teardownPauseSlot().state = _state;
        }
        Internal::setDocumentRecomputeTeardownListCaptureHookForTesting(
            &teardownPauseTrampoline);
    }

    ~ScopedTeardownCapturePause()
    {
        release();
        Internal::setDocumentRecomputeTeardownListCaptureHookForTesting(nullptr);
        std::lock_guard<std::mutex> lock(teardownPauseSlot().mutex);
        if (teardownPauseSlot().state == _state) {
            teardownPauseSlot().state.reset();
        }
    }

    ScopedTeardownCapturePause(const ScopedTeardownCapturePause&) = delete;
    ScopedTeardownCapturePause& operator=(const ScopedTeardownCapturePause&) = delete;

    bool waitForCapture(std::chrono::milliseconds timeout)
    {
        std::unique_lock<std::mutex> lock(_state->mutex);
        return _state->changed.wait_for(lock, timeout, [&] { return _state->captured; });
    }

    bool timedOut() const
    {
        std::lock_guard<std::mutex> lock(_state->mutex);
        return _state->timedOut;
    }

    void release()
    {
        {
            std::lock_guard<std::mutex> lock(_state->mutex);
            _state->released = true;
        }
        _state->changed.notify_all();
    }

private:
    std::shared_ptr<TeardownPauseState> _state;
};

// Closes a test-created document at scope exit, including after an ASSERT
// aborts a test body early.
class ScopedDocumentCloser
{
public:
    explicit ScopedDocumentCloser(std::string name)
        : _name(std::move(name))
    {}

    ~ScopedDocumentCloser()
    {
        if (GetApplication().getDocument(_name.c_str())) {
            GetApplication().closeDocument(_name.c_str());
        }
    }

    ScopedDocumentCloser(const ScopedDocumentCloser&) = delete;
    ScopedDocumentCloser& operator=(const ScopedDocumentCloser&) = delete;

private:
    std::string _name;
};
#endif

}  // namespace

class LaneTerminalFinalize: public ::testing::Test
{
protected:
    void SetUp() override
    {
        tests::initApplication();
        fineGrained.emplace(false);
        documentName = GetApplication().getUniqueDocumentName("LaneTerminalFinalize");
        document = GetApplication().newDocument(documentName.c_str(), "test");
        ASSERT_NE(document, nullptr);
        ASSERT_NE(document->executionLane(), nullptr);
    }

    void TearDown() override
    {
        if (document && GetApplication().getDocument(documentName.c_str()) == document) {
            GetApplication().closeDocument(documentName.c_str());
            document = nullptr;
        }
        // closeDocument joins the lane thread, so the presentation hook is no
        // longer running and can be cleared.
        clearPresentationHook();
        fineGrained.reset();
    }

    FeatureTest& feature(const char* name)
    {
        auto* created = document->addObject<FeatureTest>(name);
        if (!created) {
            throw std::runtime_error(std::string("failed to add FeatureTest ") + name);
        }
        return *created;
    }

    void settle()
    {
        const auto snapshot = document->recomputeAsync()->wait(kTimeout);
        if (snapshot.state != DocumentRecomputeState::Completed) {
            throw std::runtime_error(snapshot.diagnostic.empty()
                                         ? "initial recompute did not complete"
                                         : snapshot.diagnostic);
        }
    }

    std::optional<FineGrainedPreference> fineGrained;
    Document* document {nullptr};
    std::string documentName;
};

TEST_F(LaneTerminalFinalize, handlePartialFailureFinalizesCommittedSiblingsAndPresentation)
{
    auto& kept = feature("Keep");
    auto& bad = feature("Bad");
    auto& blocked = feature("Down");
    auto& other = feature("Other");
    blocked.Source1.setValue(&bad);
    settle();
    bad.ExceptionType.setValue(1);
    kept.touch();
    bad.touch();
    blocked.touch();
    other.touch();
    const auto keptCount = kept.ExecCount.getValue();
    SignalTrace trace;
    trace.watch(*document);
    PresentationProbe probe(trace.storage);
    const auto snapshot = document->recomputeAsync()->wait(kTimeout);
    ASSERT_EQ(snapshot.state, DocumentRecomputeState::PartialFailure) << snapshot.diagnostic;
    EXPECT_EQ(featureNode(snapshot, "Keep").state, DocumentRecomputeFeatureState::Committed);
    EXPECT_EQ(featureNode(snapshot, "Other").state, DocumentRecomputeFeatureState::Committed);
    EXPECT_EQ(featureNode(snapshot, "Bad").state, DocumentRecomputeFeatureState::Failed);
    EXPECT_EQ(kept.ExecCount.getValue(), keptCount + 1);
    EXPECT_TRUE(bad.isError());
    const char* diagnostic = document->getErrorDescription(&bad);
    ASSERT_NE(diagnostic, nullptr);
    EXPECT_NE(std::string(diagnostic).find("Test Exception"), std::string::npos);
    expectFailureFinalization(trace, probe.calls());
}

TEST_F(LaneTerminalFinalize, lanePartialFailureFinalizesCommittedSiblingsAndPresentation)
{
    auto& kept = feature("Keep");
    auto& bad = feature("Bad");
    auto& blocked = feature("Down");
    auto& other = feature("Other");
    blocked.Source1.setValue(&bad);
    settle();
    bad.ExceptionType.setValue(1);
    kept.touch();
    bad.touch();
    blocked.touch();
    other.touch();
    const auto keptCount = kept.ExecCount.getValue();
    TerminalWitness witness;
    witness.start();
    SignalTrace trace;
    trace.watch(*document);
    Document* const observed = document;
    ::fastsignals::scoped_connection recomputed = document->signalRecomputed.connect(
        [state = witness.state, observed](const Document&, const std::vector<DocumentObject*>&) {
            state->onRecomputed(*observed);
        });
    PresentationProbe probe(trace.storage, witness.state->presentationCallsShared);
    auto command = submitLaneRecompute(*document, "lane-partial-failure");
    CommandDrain drain {command};
    witness.bind(command);
    const auto snapshot = waitForLaneCommand(command);
    witness.join();
    expectSynchronizedTerminal(witness);
    static_cast<void>(recomputed);
    static_cast<void>(drain);
    EXPECT_EQ(snapshot.state, DocumentCommandState::Failed) << snapshot.diagnostic;
    ASSERT_TRUE(snapshot.recompute);
    EXPECT_EQ(snapshot.recompute->state, DocumentCommandRecomputeState::PartialFailure);
    RecomputeHandle recompute(
        *document, RecomputeCommandHandle(command, snapshot.recompute->id));
    EXPECT_EQ(recompute.wait(kTimeout).state, DocumentRecomputeState::PartialFailure);
    EXPECT_EQ(kept.ExecCount.getValue(), keptCount + 1);
    EXPECT_TRUE(bad.isError());
    const char* diagnostic = document->getErrorDescription(&bad);
    ASSERT_NE(diagnostic, nullptr);
    EXPECT_NE(std::string(diagnostic).find("Test Exception"), std::string::npos);
    expectFailureFinalization(trace, probe.calls());
}

TEST_F(LaneTerminalFinalize, handleCancelFinalizesCommittedPrefixAndPresentation)
{
    auto& first = feature("A");
    auto& second = feature("B");
    settle();
    first.touch();
    second.touch();
    const auto firstCount = first.ExecCount.getValue();
    const auto secondCount = second.ExecCount.getValue();
    SignalTrace trace;
    trace.watch(*document);
    PresentationProbe probe(trace.storage);
    DocumentRecomputeSnapshot snapshot;
    auto handle = document->recomputeAsync();
    rendezvousCancel(
        *document,
        [&] { snapshot = handle->wait(kTimeout); },
        [&] {
            if (!handle->cancel("cancelled mid-way")) {
                throw std::runtime_error("recompute cancel() returned false");
            }
        });
    ASSERT_EQ(snapshot.state, DocumentRecomputeState::Cancelled) << snapshot.diagnostic;
    EXPECT_EQ(featureNode(snapshot, "A").state, DocumentRecomputeFeatureState::Committed);
    EXPECT_EQ(featureNode(snapshot, "B").state, DocumentRecomputeFeatureState::Cancelled);
    EXPECT_EQ(first.ExecCount.getValue(), firstCount + 1);
    EXPECT_EQ(second.ExecCount.getValue(), secondCount);
    EXPECT_TRUE(second.isTouched());
    expectCancelFinalization(trace, probe.calls());
}

TEST_F(LaneTerminalFinalize, laneCancelFinalizesCommittedPrefixAndPresentation)
{
    auto& first = feature("A");
    auto& second = feature("B");
    settle();
    first.touch();
    second.touch();
    const auto firstCount = first.ExecCount.getValue();
    const auto secondCount = second.ExecCount.getValue();
    TerminalWitness witness;
    witness.start();
    SignalTrace trace;
    trace.watch(*document);
    Document* const observed = document;
    ::fastsignals::scoped_connection recomputed = document->signalRecomputed.connect(
        [state = witness.state, observed](const Document&, const std::vector<DocumentObject*>&) {
            state->onRecomputed(*observed);
        });
    PresentationProbe probe(trace.storage, witness.state->presentationCallsShared);
    const auto snapshot = runLaneCancel(*document, "lane-cancel-finalization", &witness);
    witness.join();
    expectSynchronizedTerminal(witness);
    static_cast<void>(recomputed);
    EXPECT_EQ(snapshot.state, DocumentCommandState::Cancelled) << snapshot.diagnostic;
    ASSERT_TRUE(snapshot.recompute);
    EXPECT_EQ(snapshot.recompute->state, DocumentCommandRecomputeState::Cancelled);
    const auto command = witness.state->waitForCommand();
    RecomputeHandle recompute(
        *document, RecomputeCommandHandle(command, snapshot.recompute->id));
    EXPECT_EQ(recompute.wait(kTimeout).state, DocumentRecomputeState::Cancelled);
    EXPECT_EQ(first.ExecCount.getValue(), firstCount + 1);
    EXPECT_EQ(second.ExecCount.getValue(), secondCount);
    EXPECT_TRUE(second.isTouched());
    expectCancelFinalization(trace, probe.calls());
}

TEST_F(LaneTerminalFinalize, boundRecomputeWaitCompletesBeforeImmediateClose)
{
    feature("Ready");
    TerminalWitness witness;
    witness.start();
    Document* const observed = document;
    ::fastsignals::scoped_connection recomputed = document->signalRecomputed.connect(
        [state = witness.state, observed](const Document&, const std::vector<DocumentObject*>&) {
            state->onRecomputed(*observed);
        });
    SignalTrace trace;
    PresentationProbe probe(trace.storage, witness.state->presentationCallsShared);
    auto command = submitLaneRecompute(*document, "bound-recompute-immediate-close");
    CommandDrain drain {command};
    witness.bind(command);
    const auto admitted = command.status();
    ASSERT_TRUE(admitted.recompute);
    RecomputeHandle recompute(
        *document, RecomputeCommandHandle(command, admitted.recompute->id));
    EXPECT_EQ(recompute.wait(kTimeout).state, DocumentRecomputeState::Completed);
    EXPECT_TRUE(command.status().terminal());
    EXPECT_TRUE(recompute.poll());
    EXPECT_TRUE(GetApplication().closeDocument(documentName.c_str()));
    document = nullptr;
    witness.join();
    expectSynchronizedTerminal(witness);
    EXPECT_EQ(recompute.status().state, DocumentRecomputeState::Cancelled);
    static_cast<void>(recomputed);
    static_cast<void>(drain);
}

TEST_F(LaneTerminalFinalize, boundRecomputeReportsPresentationFailure)
{
    feature("Ready");
    SignalTrace trace;
    PresentationProbe probe(trace.storage, nullptr, true);
    auto command = submitLaneRecompute(*document, "bound-recompute-presentation-failure");
    CommandDrain drain {command};
    const auto admitted = command.status();
    ASSERT_TRUE(admitted.recompute);
    RecomputeHandle recompute(
        *document, RecomputeCommandHandle(command, admitted.recompute->id));
    const auto snapshot = recompute.wait(kTimeout);
    EXPECT_EQ(snapshot.state, DocumentRecomputeState::PartialFailure);
    EXPECT_NE(snapshot.diagnostic.find("test presentation finalization failure"), std::string::npos);
    const auto commandSnapshot = command.status();
    EXPECT_EQ(commandSnapshot.state, DocumentCommandState::Failed);
    ASSERT_TRUE(commandSnapshot.recompute);
    EXPECT_EQ(commandSnapshot.recompute->state,
              DocumentCommandRecomputeState::PartialFailure);
    EXPECT_EQ(commandSnapshot.recompute->diagnostic, commandSnapshot.diagnostic);
    RecomputeHandle direct(
        *document, static_cast<DocumentRecomputeId>(commandSnapshot.recompute->id));
    const auto directSnapshot = direct.status();
    EXPECT_EQ(directSnapshot.state, DocumentRecomputeState::PartialFailure);
    EXPECT_EQ(directSnapshot.diagnostic, commandSnapshot.diagnostic);
    EXPECT_TRUE(recompute.poll());
    static_cast<void>(drain);
}

TEST_F(LaneTerminalFinalize, boundRecomputeCancelsBeforeCoordinatorSubmission)
{
    for (const char* reason : {"", "cancel before coordinator submission"}) {
        auto command = document->executionLane()->dispatchToOwner([&] {
            auto admitted = submitLaneRecompute(*document, "bound-recompute-cancel-before-submit");
            const auto snapshot = admitted.status();
            if (!snapshot.recompute) {
                throw std::runtime_error("admitted recompute has no observation");
            }
            RecomputeHandle recompute(
                *document, RecomputeCommandHandle(admitted, snapshot.recompute->id));
            EXPECT_TRUE(recompute.cancel(reason));
            return admitted;
        });
        CommandDrain drain {command};
        const auto admitted = command.status();
        ASSERT_TRUE(admitted.recompute);
        RecomputeHandle recompute(
            *document, RecomputeCommandHandle(command, admitted.recompute->id));
        const auto snapshot = recompute.wait(kTimeout);
        EXPECT_EQ(snapshot.state, DocumentRecomputeState::Cancelled);
        EXPECT_EQ(snapshot.diagnostic, *reason ? reason : "command cancelled");
        EXPECT_TRUE(recompute.poll());
        const auto commandSnapshot = command.status();
        EXPECT_EQ(commandSnapshot.state, DocumentCommandState::Cancelled);
        ASSERT_TRUE(commandSnapshot.recompute);
        EXPECT_EQ(commandSnapshot.recompute->state, DocumentCommandRecomputeState::Cancelled);
        EXPECT_EQ(commandSnapshot.recompute->diagnostic, commandSnapshot.diagnostic);
        RecomputeHandle direct(
            *document, static_cast<DocumentRecomputeId>(commandSnapshot.recompute->id));
        const auto directSnapshot = direct.status();
        EXPECT_EQ(directSnapshot.state, DocumentRecomputeState::Cancelled);
        EXPECT_EQ(directSnapshot.diagnostic, commandSnapshot.diagnostic);
        static_cast<void>(drain);
    }
}

TEST_F(LaneTerminalFinalize, directHandleWaitBeforeCoordinatorBindingReportsRunning)
{
    DocumentRecomputeSnapshot observed;
    DocumentRecomputeId admittedId {0};
    bool coordinatorBoundBeforeWait = true;
    std::chrono::steady_clock::duration waitDuration {};

    // The owner runs this dispatch before executeActiveRecompute submits the
    // admitted command, so the direct handle wait starts pre-binding.
    auto command = document->executionLane()->dispatchToOwner([&] {
        auto admitted = submitLaneRecompute(*document, "direct-handle-prebinding-wait");
        const auto admission = admitted.status();
        if (!admission.recompute || admission.recompute->id == 0) {
            throw std::runtime_error("admitted recompute has no observation");
        }
        admittedId = static_cast<DocumentRecomputeId>(admission.recompute->id);
        coordinatorBoundBeforeWait = document->recomputeCoordinator().status(admittedId).has_value();
        RecomputeHandle recompute(*document, admittedId);
        const auto started = std::chrono::steady_clock::now();
        observed = recompute.wait(kTimeout);
        waitDuration = std::chrono::steady_clock::now() - started;
        return admitted;
    });
    CommandDrain drain {command};

    EXPECT_FALSE(coordinatorBoundBeforeWait);
    EXPECT_EQ(observed.id, admittedId);
    EXPECT_EQ(observed.state, DocumentRecomputeState::Running) << observed.diagnostic;
    EXPECT_EQ(observed.diagnostic, "admitted; awaiting owner-thread coordinator submit");
    EXPECT_LT(waitDuration, std::chrono::seconds(5));

    const auto completed = waitForLaneCommand(command);
    EXPECT_EQ(completed.state, DocumentCommandState::Completed) << completed.diagnostic;
    RecomputeHandle recompute(*document, admittedId);
    const auto terminal = recompute.wait(std::chrono::milliseconds(0));
    EXPECT_EQ(terminal.id, admittedId);
    EXPECT_EQ(terminal.state, DocumentRecomputeState::Completed) << terminal.diagnostic;
    static_cast<void>(drain);
}

TEST_F(LaneTerminalFinalize, laneAndHandleWaitPublishPartialFailureOnce)
{
    auto& kept = feature("Keep");
    auto& bad = feature("Bad");
    settle();
    bad.ExceptionType.setValue(1);
    kept.touch();
    bad.touch();
    SignalTrace trace;
    trace.watch(*document);
    PresentationProbe probe(trace.storage);
    auto command = submitLaneRecompute(*document, "lane-and-handle-once");
    CommandDrain drain {command};
    const auto laneSnapshot = waitForLaneCommand(command);
    static_cast<void>(drain);
    EXPECT_EQ(laneSnapshot.state, DocumentCommandState::Failed) << laneSnapshot.diagnostic;
    ASSERT_TRUE(laneSnapshot.recompute);
    ASSERT_NE(laneSnapshot.recompute->id, 0U);
    // The lane must already have published. A following handle wait shares the
    // one-shot claim and must not publish again. Waiting while the lane command
    // is still active nests inside the owner pump and observes a stale snapshot.
    const int callsAfterLane = probe.calls();
    RecomputeHandle handle(
        *document, static_cast<DocumentRecomputeId>(laneSnapshot.recompute->id));
    const auto handleSnapshot = handle.wait(kTimeout);
    EXPECT_EQ(handleSnapshot.state, DocumentRecomputeState::PartialFailure)
        << handleSnapshot.diagnostic;
    EXPECT_EQ(callsAfterLane, 1);
    EXPECT_EQ(probe.calls(), 1);
    EXPECT_EQ(positions(trace.events, "recomputedObject:Keep").size(), 1U) << joinTrace(trace.events);
    EXPECT_EQ(positions(trace.events, "recomputedObject:Bad").size(), 0U) << joinTrace(trace.events);
    EXPECT_EQ(positions(trace.events, "recomputed:Bad,Keep").size(), 1U) << joinTrace(trace.events);
    EXPECT_EQ(positions(trace.events, "presentation").size(), 1U) << joinTrace(trace.events);
}

TEST_F(LaneTerminalFinalize, lanePartialFailureObserverResubmitDoesNotRepublish)
{
    auto& kept = feature("Keep");
    auto& bad = feature("Bad");
    settle();
    bad.ExceptionType.setValue(1);
    kept.touch();
    bad.touch();
    TerminalWitness witness;
    witness.resubmit = true;
    witness.start();
    SignalTrace trace;
    trace.watch(*document);
    Document* const observed = document;
    ::fastsignals::scoped_connection recomputed = document->signalRecomputed.connect(
        [state = witness.state, observed](const Document&, const std::vector<DocumentObject*>&) {
            state->onRecomputed(*observed);
        });
    PresentationProbe probe(trace.storage, witness.state->presentationCallsShared);
    auto command = submitLaneRecompute(*document, "lane-reenter-outer");
    CommandDrain drain {command};
    witness.bind(command);
    const auto snapshot = waitForLaneCommand(command);
    witness.join();
    EXPECT_EQ(snapshot.state, DocumentCommandState::Failed) << snapshot.diagnostic;
    ASSERT_TRUE(snapshot.recompute);
    EXPECT_EQ(snapshot.recompute->state, DocumentCommandRecomputeState::PartialFailure);
    EXPECT_TRUE(witness.resubmitAttempted);
    EXPECT_EQ(witness.resubmitRecompute, DocumentCommandSubmitResult::Busy);
    EXPECT_EQ(witness.resubmitClose, DocumentCommandSubmitResult::Busy);
    expectSynchronizedTerminal(witness);
    EXPECT_EQ(positions(trace.events, "recomputedObject:Keep").size(), 1U) << joinTrace(trace.events);
    EXPECT_EQ(positions(trace.events, "recomputedObject:Bad").size(), 0U) << joinTrace(trace.events);
    EXPECT_EQ(positions(trace.events, "recomputed:Bad,Keep").size(), 1U) << joinTrace(trace.events);
    EXPECT_EQ(probe.calls(), 1);
    static_cast<void>(recomputed);
    static_cast<void>(drain);
}

#if defined(FREECAD_DOCUMENTFILEWRITER_TEST_API)
TEST_F(LaneTerminalFinalize, recomputeTeardownPinsForeignDocumentUntilItFinishes)
{
    ScopedGuiMainThread guiMainThread;

    const auto foreignName =
        GetApplication().getUniqueDocumentName("TeardownPinnedForeign");
    auto* foreign = GetApplication().newDocument(foreignName.c_str(), "foreign");
    ASSERT_NE(foreign, nullptr);
    ScopedDocumentCloser foreignCloser(foreignName);

    // A queued foreign removal makes the teardown touch the peer's private
    // state after the document-list capture, not just its atomics.
    auto* pending = foreign->addObject<FeatureTest>("Pending");
    ASSERT_NE(pending, nullptr);
    pending->setStatus(ObjectStatus::PendingRecompute, true);
    foreign->removeObject(pending);
    pending->setStatus(ObjectStatus::PendingRecompute, false);
    ASSERT_TRUE(foreign->getMutationReadiness().pendingRemoval);

    int stableCalls = 0;
    auto stableConnection = foreign->signalBecameStable.connect(
        [&stableCalls](const Document&) { ++stableCalls; });

    ScopedTeardownCapturePause pause(*document);
    std::thread teardown([&] {
        Internal::DocumentRecomputeTeardownTestAccess::finalizeTeardown(*document);
    });
    // Release the pause before joining so an ASSERT failure above cannot leave
    // the worker blocked in the capture hook.
    struct TeardownJoin
    {
        ScopedTeardownCapturePause& pause;
        std::thread& teardown;

        ~TeardownJoin()
        {
            pause.release();
            if (teardown.joinable()) {
                teardown.join();
            }
        }
    } join {pause, teardown};

    ASSERT_TRUE(pause.waitForCapture(kTimeout)) << "teardown did not reach list capture";

    // The teardown must own a lifetime admission on every document it captured
    // before it dereferences that document. Without the pin this is false and
    // the GUI close below destroys the foreign document under the teardown.
    ASSERT_TRUE(foreign->collaborationService().closeAdmissionActive());
    EXPECT_FALSE(GetApplication().closeDocument(foreignName.c_str()));
    EXPECT_EQ(GetApplication().getDocument(foreignName.c_str()), foreign);

    pause.release();
    join.teardown.join();

    EXPECT_FALSE(pause.timedOut());
    EXPECT_EQ(stableCalls, 1);
    EXPECT_EQ(foreign->getObject("Pending"), nullptr);
    EXPECT_TRUE(foreign->getMutationReadiness().ready);

    stableConnection.disconnect();
    EXPECT_TRUE(GetApplication().closeDocument(foreignName.c_str()));
    EXPECT_EQ(GetApplication().getDocument(foreignName.c_str()), nullptr);
}

TEST_F(LaneTerminalFinalize, closeWaitsForForeignRecomputeTeardownEnd)
{
    const auto closingName =
        GetApplication().getUniqueDocumentName("DeferredCloseTeardown");
    auto* closing = GetApplication().newDocument(closingName.c_str(), "closing");
    ASSERT_NE(closing, nullptr);
    ScopedDocumentCloser closingCloser(closingName);

    ScopedTeardownCapturePause pause(*document);
    std::promise<void> teardownDone;
    auto teardownFinished = teardownDone.get_future();
    std::thread teardown([&] {
        Internal::DocumentRecomputeTeardownTestAccess::finalizeTeardown(*document);
        teardownDone.set_value();
    });
    struct TeardownJoin
    {
        ScopedTeardownCapturePause& pause;
        std::thread& teardown;

        ~TeardownJoin()
        {
            pause.release();
            if (teardown.joinable()) {
                teardown.join();
            }
        }
    } join {pause, teardown};

    ASSERT_TRUE(pause.waitForCapture(kTimeout)) << "teardown did not reach list capture";
    ASSERT_TRUE(closing->collaborationService().closeAdmissionActive());

    bool stableProbeRan = false;
    auto stableProbe = document->signalBecameStable.connect(
        [&](const Document&) {
            if (stableProbeRan) {
                return;
            }
            stableProbeRan = true;
            EXPECT_FALSE(GetApplication().closeDocument(closingName.c_str()));
            EXPECT_EQ(GetApplication().getDocument(closingName.c_str()), closing);
        });

    TestGuiDispatcher dispatcher;
    auto handle = closing->executionHandle();
    DocumentCommand command;
    command.kind = DocumentCommandKind::Close;
    command.document = handle.identity();
    const auto outcome = handle.trySubmit(std::move(command));
    ASSERT_TRUE(outcome.accepted()) << outcome.diagnostic;
    DocumentCommandHandle closeHandle(outcome.commandId, handle.identity());
    ASSERT_TRUE(dispatcher.runOne(kTimeout));

    EXPECT_FALSE(closeHandle.status().terminal())
        << closeHandle.status().diagnostic;
    EXPECT_EQ(GetApplication().getDocument(closingName.c_str()), closing);

    pause.release();
    while (teardownFinished.wait_for(std::chrono::milliseconds::zero())
           != std::future_status::ready) {
        static_cast<void>(dispatcher.runOne(std::chrono::milliseconds(20)));
    }
    join.teardown.join();
    stableProbe.disconnect();
    EXPECT_TRUE(stableProbeRan);
    const auto deadline = std::chrono::steady_clock::now() + kTimeout;
    while (!closeHandle.status().terminal()
           && std::chrono::steady_clock::now() < deadline) {
        static_cast<void>(dispatcher.runOne(std::chrono::milliseconds(50)));
    }
    const auto snapshot = closeHandle.status();
    EXPECT_EQ(snapshot.state, DocumentCommandState::Completed) << snapshot.diagnostic;
    EXPECT_EQ(GetApplication().getDocument(closingName.c_str()), nullptr);
}

TEST_F(LaneTerminalFinalize, closeWaitsForAtomicPresentationCallbackEnd)
{
    const auto closingName =
        GetApplication().getUniqueDocumentName("DeferredCloseAtomic");
    auto* closing = GetApplication().newDocument(closingName.c_str(), "closing");
    ASSERT_NE(closing, nullptr);
    ScopedDocumentCloser closingCloser(closingName);

    struct AtomicHolder
    {
        Document& target;
        std::promise<void> entered;
        std::promise<void> release;
        std::future<void> releaseFuture {release.get_future()};
        std::future<void> enteredFuture {entered.get_future()};
        std::thread worker;
        bool released {false};

        explicit AtomicHolder(Document& target)
            : target(target)
        {
            worker = std::thread([this] {
                beginAtomicPresentationMutationTarget(this->target);
                struct End
                {
                    Document& target;
                    ~End()
                    {
                        endAtomicPresentationMutationTarget(target);
                    }
                } end {this->target};
                entered.set_value();
                releaseFuture.wait();
            });
        }

        void releaseAndJoin()
        {
            if (!released) {
                released = true;
                release.set_value();
            }
            if (worker.joinable()) {
                worker.join();
            }
        }

        ~AtomicHolder()
        {
            releaseAndJoin();
        }
    } holder(*document);
    ASSERT_EQ(holder.enteredFuture.wait_for(kTimeout), std::future_status::ready);

    TestGuiDispatcher dispatcher;
    auto handle = closing->executionHandle();
    DocumentCommand command;
    command.kind = DocumentCommandKind::Close;
    command.document = handle.identity();
    const auto outcome = handle.trySubmit(std::move(command));
    ASSERT_TRUE(outcome.accepted()) << outcome.diagnostic;
    DocumentCommandHandle closeHandle(outcome.commandId, handle.identity());
    ASSERT_TRUE(dispatcher.runOne(kTimeout));

    EXPECT_FALSE(closeHandle.status().terminal())
        << closeHandle.status().diagnostic;
    EXPECT_EQ(GetApplication().getDocument(closingName.c_str()), closing);

    holder.releaseAndJoin();
    const auto deadline = std::chrono::steady_clock::now() + kTimeout;
    while (!closeHandle.status().terminal()
           && std::chrono::steady_clock::now() < deadline) {
        static_cast<void>(dispatcher.runOne(std::chrono::milliseconds(50)));
    }
    const auto snapshot = closeHandle.status();
    EXPECT_EQ(snapshot.state, DocumentCommandState::Completed) << snapshot.diagnostic;
    EXPECT_EQ(GetApplication().getDocument(closingName.c_str()), nullptr);
}

TEST_F(LaneTerminalFinalize, deferredCloseCanBeCancelledWhileWaiting)
{
    const auto closingName =
        GetApplication().getUniqueDocumentName("DeferredCloseCancelled");
    auto* closing = GetApplication().newDocument(closingName.c_str(), "closing");
    ASSERT_NE(closing, nullptr);
    ScopedDocumentCloser closingCloser(closingName);

    ScopedTeardownCapturePause pause(*document);
    std::promise<void> teardownDone;
    auto teardownFinished = teardownDone.get_future();
    std::thread teardown([&] {
        Internal::DocumentRecomputeTeardownTestAccess::finalizeTeardown(*document);
        teardownDone.set_value();
    });
    struct TeardownJoin
    {
        ScopedTeardownCapturePause& pause;
        std::thread& teardown;

        ~TeardownJoin()
        {
            pause.release();
            if (teardown.joinable()) {
                teardown.join();
            }
        }
    } join {pause, teardown};

    ASSERT_TRUE(pause.waitForCapture(kTimeout)) << "teardown did not reach list capture";

    TestGuiDispatcher dispatcher;
    auto handle = closing->executionHandle();
    DocumentCommand command;
    command.kind = DocumentCommandKind::Close;
    command.document = handle.identity();
    const auto outcome = handle.trySubmit(std::move(command));
    ASSERT_TRUE(outcome.accepted()) << outcome.diagnostic;
    DocumentCommandHandle closeHandle(outcome.commandId, handle.identity());
    ASSERT_TRUE(dispatcher.runOne(kTimeout));
    EXPECT_FALSE(closeHandle.status().terminal());
    EXPECT_TRUE(closeHandle.cancel("cancel deferred close"));
    const auto snapshot = waitForLaneCommand(closeHandle);
    EXPECT_EQ(snapshot.state, DocumentCommandState::Cancelled) << snapshot.diagnostic;
    EXPECT_EQ(GetApplication().getDocument(closingName.c_str()), closing);

    pause.release();
    while (teardownFinished.wait_for(std::chrono::milliseconds::zero())
           != std::future_status::ready) {
        static_cast<void>(dispatcher.runOne(std::chrono::milliseconds(20)));
    }
    join.teardown.join();
    EXPECT_TRUE(GetApplication().closeDocument(closingName.c_str()));
    EXPECT_EQ(GetApplication().getDocument(closingName.c_str()), nullptr);
}
#endif

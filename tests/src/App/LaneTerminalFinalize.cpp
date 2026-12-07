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
#include <future>
#include <memory>
#include <limits>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <App/Application.h>
#include <App/CollaborationRegistry.h>
#include <App/Document.h>
#include <App/DocumentCollaborationService.h>
#include <App/DocumentCommand.h>
#include <App/DocumentCommandHandle.h>
#include <App/DocumentExecutionLane.h>
#include <App/DocumentObject.h>
#include <App/DocumentPresentationBoundary.h>
#include <App/DocumentRecomputeCoordinator.h>
#include <App/DocumentWouldBlock.h>
#include <App/Expression.h>
#include <App/FeatureTest.h>
#include <App/MainThreadSignal.h>
#include <App/ObjectIdentifier.h>
#include <App/RecomputeHandle.h>
#include <Base/Exception.h>
#include <Base/Parameter.h>
#include <QTemporaryDir>
#include <QScopeGuard>
#include <fastsignals/connection.h>

#include <src/App/InitApplication.h>
#include "DocumentCollaborationTestAccess.h"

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
    EXPECT_EQ(command.status().state, DocumentCommandState::Failed);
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
        EXPECT_EQ(command.status().state, DocumentCommandState::Cancelled);
        static_cast<void>(drain);
    }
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

namespace {

class ScopedTeardownGuiDispatcher
{
public:
    ScopedTeardownGuiDispatcher()
        : _state(std::make_shared<State>(std::this_thread::get_id()))
    {
        {
            std::lock_guard<std::mutex> lock(activeMutex());
            activeState() = _state;
        }
        MainThreadSignalConfig::setHooks(&isMain, &invoke);
        MainThreadSignalConfig::setServiceHook(&service);
    }

    ~ScopedTeardownGuiDispatcher()
    {
        MainThreadSignalConfig::setServiceHook(nullptr);
        MainThreadSignalConfig::setHooks(nullptr, nullptr);
        {
            std::lock_guard<std::mutex> lock(activeMutex());
            if (activeState() == _state) {
                activeState().reset();
            }
        }
        std::deque<std::shared_ptr<Task>> remaining;
        {
            std::lock_guard<std::mutex> lock(_state->mutex);
            _state->stopped = true;
            remaining.swap(_state->tasks);
        }
        _state->changed.notify_all();
        for (const auto& task : remaining) {
            {
                std::lock_guard<std::mutex> lock(task->mutex);
                task->done = true;
            }
            task->changed.notify_all();
        }
    }

    ScopedTeardownGuiDispatcher(const ScopedTeardownGuiDispatcher&) = delete;
    ScopedTeardownGuiDispatcher& operator=(const ScopedTeardownGuiDispatcher&) = delete;

    [[nodiscard]] bool invokeTimedOut() const
    {
        std::lock_guard<std::mutex> lock(_state->mutex);
        return _state->invokeTimedOut;
    }

private:
    struct Task
    {
        std::function<void()> callback;
        std::mutex mutex;
        std::condition_variable changed;
        bool done {false};
    };

    struct State
    {
        explicit State(std::thread::id mainThread)
            : main(mainThread)
        {}

        const std::thread::id main;
        std::mutex mutex;
        std::condition_variable changed;
        std::deque<std::shared_ptr<Task>> tasks;
        bool stopped {false};
        bool invokeTimedOut {false};
    };

    static std::mutex& activeMutex()
    {
        static std::mutex mutex;
        return mutex;
    }

    static std::shared_ptr<State>& activeState()
    {
        static std::shared_ptr<State> state;
        return state;
    }

    static std::shared_ptr<State> currentState()
    {
        std::lock_guard<std::mutex> lock(activeMutex());
        return activeState();
    }

    static bool isMain()
    {
        const auto state = currentState();
        return state && std::this_thread::get_id() == state->main;
    }

    static void invoke(std::function<void()>&& callback, const bool blocking)
    {
        const auto state = currentState();
        if (!state || std::this_thread::get_id() == state->main) {
            callback();
            return;
        }
        auto task = std::make_shared<Task>();
        task->callback = std::move(callback);
        {
            std::lock_guard<std::mutex> lock(state->mutex);
            if (state->stopped) {
                return;
            }
            state->tasks.push_back(task);
        }
        state->changed.notify_one();
        if (!blocking) {
            return;
        }
        std::unique_lock<std::mutex> lock(task->mutex);
        if (!task->changed.wait_for(lock, kTimeout, [&] { return task->done; })) {
            std::lock_guard<std::mutex> stateLock(state->mutex);
            state->invokeTimedOut = true;
        }
    }

    static void service(const std::chrono::milliseconds maxWait)
    {
        const auto state = currentState();
        if (!state || std::this_thread::get_id() != state->main) {
            return;
        }
        std::deque<std::shared_ptr<Task>> ready;
        {
            std::unique_lock<std::mutex> lock(state->mutex);
            if (state->tasks.empty() && !state->stopped) {
                state->changed.wait_for(lock, maxWait, [&] {
                    return !state->tasks.empty() || state->stopped;
                });
            }
            ready.swap(state->tasks);
        }
        for (const auto& task : ready) {
            struct DoneGuard
            {
                std::shared_ptr<Task> item;
                ~DoneGuard()
                {
                    {
                        std::lock_guard<std::mutex> lock(item->mutex);
                        item->done = true;
                    }
                    item->changed.notify_all();
                }
            } doneGuard {task};
            MainThreadSignalConfig::BlockingInvokeScope blockingScope;
            task->callback();
        }
    }

    std::shared_ptr<State> _state;
};

#if defined(FREECAD_DOCUMENTFILEWRITER_TEST_API)
struct TeardownCapturePauseState
{
    const Document* target {nullptr};
    std::mutex mutex;
    std::condition_variable changed;
    bool captured {false};
    bool released {false};
    bool timedOut {false};
};

struct TeardownCapturePauseSlot
{
    std::mutex mutex;
    std::shared_ptr<TeardownCapturePauseState> state;
};

TeardownCapturePauseSlot& teardownCapturePauseSlot()
{
    static auto* slot = new TeardownCapturePauseSlot();
    return *slot;
}

void teardownCapturePauseTrampoline(const Document& document)
{
    std::shared_ptr<TeardownCapturePauseState> state;
    {
        std::lock_guard<std::mutex> lock(teardownCapturePauseSlot().mutex);
        state = teardownCapturePauseSlot().state;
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
        : _state(std::make_shared<TeardownCapturePauseState>())
    {
        _state->target = &target;
        {
            std::lock_guard<std::mutex> lock(teardownCapturePauseSlot().mutex);
            teardownCapturePauseSlot().state = _state;
        }
        Internal::setDocumentRecomputeTeardownListCaptureHookForTesting(
            &teardownCapturePauseTrampoline);
    }

    ~ScopedTeardownCapturePause()
    {
        release();
        Internal::setDocumentRecomputeTeardownListCaptureHookForTesting(nullptr);
        std::lock_guard<std::mutex> lock(teardownCapturePauseSlot().mutex);
        if (teardownCapturePauseSlot().state == _state) {
            teardownCapturePauseSlot().state.reset();
        }
    }

    ScopedTeardownCapturePause(const ScopedTeardownCapturePause&) = delete;
    ScopedTeardownCapturePause& operator=(const ScopedTeardownCapturePause&) = delete;

    [[nodiscard]] bool isCaptured() const
    {
        std::lock_guard<std::mutex> lock(_state->mutex);
        return _state->captured;
    }

    [[nodiscard]] bool timedOut() const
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
    std::shared_ptr<TeardownCapturePauseState> _state;
};
#endif

}  // namespace

class RecomputeTeardownLifetimeTest: public ::testing::Test
{
protected:
    static void SetUpTestSuite()
    {
        tests::initApplication();
    }

    void TearDown() override
    {
        for (auto it = _documentNames.rbegin(); it != _documentNames.rend(); ++it) {
            if (GetApplication().getDocument(it->c_str())) {
                GetApplication().closeDocument(it->c_str());
            }
        }
        _documentNames.clear();
    }

    Document* createDocument(const char* prefix)
    {
        const auto name = GetApplication().getUniqueDocumentName(prefix);
        auto* doc = GetApplication().newDocument(name.c_str(), prefix);
        if (doc) {
            _documentNames.push_back(name);
        }
        return doc;
    }

private:
    std::vector<std::string> _documentNames;
};

namespace
{
using TeardownAccess = Internal::DocumentCollaborationConcurrencyTestAccess;

FeatureTest* queueTeardownRemoval(Document& document, const char* name = "Pending")
{
    auto* object = document.addObject<FeatureTest>(name);
    if (!object) throw std::runtime_error("failed to create pending-removal test object");
    object->setStatus(ObjectStatus::PendingRecompute, true);
    document.removeObject(object);
    object->setStatus(ObjectStatus::PendingRecompute, false);
    return object;
}
}  // namespace

TEST_F(RecomputeTeardownLifetimeTest, depthOverflowAndNestedEntryRestoreLifetimeProtection)
{
    auto* caller = createDocument("TeardownDepthCaller");
    auto* first = createDocument("TeardownDepthFirst");
    auto* overflowing = createDocument("TeardownDepthOverflow");
    ASSERT_NE(caller, nullptr);
    ASSERT_NE(first, nullptr);
    ASSERT_NE(overflowing, nullptr);
    auto& self = TeardownAccess::state(*caller);
    auto& peer = TeardownAccess::state(*overflowing);
    const auto reset = qScopeGuard([&] {
        self.collaborationStableNotificationDepth.store(0);
        self.collaborationRecomputeTeardownDepth.store(0);
        peer.collaborationStableNotificationDepth.store(0);
    });
    constexpr auto maximum = std::numeric_limits<unsigned int>::max();
    self.collaborationStableNotificationDepth.store(maximum);
    EXPECT_THROW(TeardownAccess::finalizeTeardown(*caller), Base::RuntimeError);
    EXPECT_EQ(self.collaborationStableNotificationDepth.load(), maximum);
    EXPECT_EQ(self.collaborationRecomputeTeardownDepth.load(), 0);
    self.collaborationStableNotificationDepth.store(0);
    self.collaborationRecomputeTeardownDepth.store(1);
    EXPECT_NO_THROW(TeardownAccess::finalizeTeardown(*caller));
    EXPECT_EQ(self.collaborationRecomputeTeardownDepth.load(), 1);
    EXPECT_EQ(self.collaborationStableNotificationDepth.load(), 0);
    self.collaborationRecomputeTeardownDepth.store(0);

    queueTeardownRemoval(*first);
    queueTeardownRemoval(*overflowing);
    peer.collaborationStableNotificationDepth.store(maximum);
    EXPECT_THROW(TeardownAccess::finalizeTeardown(*caller), Base::RuntimeError);
    EXPECT_EQ(peer.collaborationStableNotificationDepth.load(), maximum);
    EXPECT_EQ(TeardownAccess::state(*first).collaborationStableNotificationDepth.load(), 0);
    EXPECT_FALSE(first->getMutationReadiness().recomputing);
    EXPECT_TRUE(first->getMutationReadiness().pendingRemoval);
    EXPECT_TRUE(caller->getMutationReadiness().ready);
    peer.collaborationStableNotificationDepth.store(0);
    EXPECT_NO_THROW(TeardownAccess::finalizeTeardown(*caller));
    EXPECT_EQ(first->getObject("Pending"), nullptr);
    EXPECT_EQ(overflowing->getObject("Pending"), nullptr);
}

TEST_F(RecomputeTeardownLifetimeTest, foreignGuardStatesRetainPendingRemovalUntilReleased)
{
    auto* caller = createDocument("TeardownGuardCaller");
    auto* foreign = createDocument("TeardownGuardForeign");
    ASSERT_NE(caller, nullptr);
    ASSERT_NE(foreign, nullptr);
    auto& state = TeardownAccess::state(*foreign);
    const auto clear = [&] {
        foreign->setStatus(Document::Recomputing, false);
        foreign->setStatus(Document::Restoring, false);
        state.collaborationReplayingNotifications = false;
        state.collaborationLifecycleMutationBlockDepth.store(0);
        state.collaborationRecomputeTeardownDepth.store(0);
    };
    const auto reset = qScopeGuard(clear);
    for (int guard = 0; guard != 5; ++guard) {
        SCOPED_TRACE(guard);
        auto* pending = queueTeardownRemoval(*foreign);
        if (guard == 0) foreign->setStatus(Document::Recomputing, true);
        if (guard == 1) foreign->setStatus(Document::Restoring, true);
        if (guard == 2) state.collaborationReplayingNotifications = true;
        if (guard == 3) state.collaborationLifecycleMutationBlockDepth.store(1);
        if (guard == 4) state.collaborationRecomputeTeardownDepth.store(1);
        EXPECT_NO_THROW(TeardownAccess::finalizeTeardown(*caller));
        EXPECT_EQ(foreign->getObject("Pending"), pending);
        clear();
        EXPECT_NO_THROW(TeardownAccess::finalizeTeardown(*caller));
        EXPECT_EQ(foreign->getObject("Pending"), nullptr);
        EXPECT_TRUE(foreign->getMutationReadiness().ready);
    }
}

TEST_F(RecomputeTeardownLifetimeTest, stalePendingReferencesCannotDeleteAnotherDocumentsObject)
{
    auto* caller = createDocument("TeardownStaleCaller");
    auto* foreign = createDocument("TeardownStaleForeign");
    ASSERT_NE(caller, nullptr);
    ASSERT_NE(foreign, nullptr);
    auto* target = caller->addObject<FeatureTest>("Keep");
    auto* removed = foreign->addObject<FeatureTest>("Gone");
    ASSERT_NE(target, nullptr);
    ASSERT_NE(removed, nullptr);
    DocumentObjectT stale(removed);
    foreign->removeObject(removed);
    auto& state = TeardownAccess::state(*foreign);
    state.pendingRemove.emplace_back(target);
    state.pendingRemove.push_back(stale);
    state.pendingRemoveQueued.store(true);
    EXPECT_NO_THROW(TeardownAccess::finalizeTeardown(*caller));
    EXPECT_EQ(caller->getObject("Keep"), target);
    EXPECT_TRUE(state.pendingRemove.empty());
    EXPECT_FALSE(state.pendingRemoveQueued.load());
    EXPECT_TRUE(foreign->getMutationReadiness().ready);
}

TEST_F(RecomputeTeardownLifetimeTest, laneLessPeerUsesSynchronousDeletionAndStableNotification)
{
    auto* caller = createDocument("TeardownLegacyCaller");
    auto* foreign = createDocument("TeardownLegacyForeign");
    ASSERT_NE(caller, nullptr);
    ASSERT_NE(foreign, nullptr);
    TeardownAccess::state(*foreign).executionLane.reset();
    queueTeardownRemoval(*foreign);
    int stable = 0;
    const auto callingThread = std::this_thread::get_id();
    fastsignals::scoped_connection observer = foreign->signalBecameStable.connect(
        [&](const Document&) {
            EXPECT_EQ(std::this_thread::get_id(), callingThread);
            ++stable;
        });
    EXPECT_NO_THROW(TeardownAccess::finalizeTeardown(*caller));
    EXPECT_EQ(foreign->getObject("Pending"), nullptr);
    EXPECT_EQ(stable, 1);
    TeardownAccess::state(*caller).executionLane.reset();
    auto* worker = createDocument("TeardownLegacyWorker");
    ASSERT_NE(worker, nullptr);
    queueTeardownRemoval(*worker);
    EXPECT_NO_THROW(TeardownAccess::finalizeTeardown(*caller));
    EXPECT_EQ(worker->getObject("Pending"), nullptr);
}

TEST_F(RecomputeTeardownLifetimeTest, shutdownBetweenAdmissionAndDispatchRemainsBestEffort)
{
    for (const bool duringStable : {false, true}) {
        SCOPED_TRACE(duringStable);
        auto* caller = createDocument("TeardownShutdownCaller");
        auto* first = createDocument("TeardownShutdownFirst");
        auto* second = createDocument("TeardownShutdownSecond");
        ASSERT_NE(caller, nullptr);
        ASSERT_NE(first, nullptr);
        ASSERT_NE(second, nullptr);
        auto* pending = queueTeardownRemoval(*second);
        queueTeardownRemoval(*first);
        int stable = 0;
        fastsignals::scoped_connection deletion = first->signalDeletedObject.connect(
            [&](const DocumentObject&) {
                if (!duringStable) second->executionLane()->requestShutdown("admission race");
            });
        fastsignals::scoped_connection publication = first->signalBecameStable.connect(
            [&](const Document&) {
                if (duringStable) second->executionLane()->requestShutdown("publication race");
            });
        fastsignals::scoped_connection observed = second->signalBecameStable.connect(
            [&](const Document&) { ++stable; });
        EXPECT_NO_THROW(TeardownAccess::finalizeTeardown(*caller));
        EXPECT_EQ(second->getObject("Pending"), duringStable ? nullptr : pending);
        EXPECT_FALSE(second->getMutationReadiness().recomputing);
        EXPECT_EQ(stable, 0);
    }
}

#if defined(FREECAD_DOCUMENTFILEWRITER_TEST_API)
TEST_F(RecomputeTeardownLifetimeTest, guiTeardownReleasesGilAndServicesForeignOwnerCallbacks)
{
    ScopedTeardownGuiDispatcher dispatcher;
    auto* caller = createDocument("TeardownGuiWaitCaller");
    auto* foreign = createDocument("TeardownGuiWaitForeign");
    ASSERT_NE(caller, nullptr);
    ASSERT_NE(foreign, nullptr);
    queueTeardownRemoval(*foreign);
    bool serviced = false;
    fastsignals::scoped_connection observer = foreign->signalDeletedObject.connect(
        [&](const DocumentObject&) {
            {
                Base::PyGILStateLocker gil;
                EXPECT_TRUE(PyGILState_Check());
            }
            MainThreadSignalConfig::invoke([&] { serviced = true; }, true);
        });
    {
        Base::PyGILStateLocker gil;
        EXPECT_NO_THROW(TeardownAccess::finalizeTeardown(*caller));
    }
    EXPECT_TRUE(serviced);
    EXPECT_FALSE(dispatcher.invokeTimedOut());
    EXPECT_EQ(foreign->getObject("Pending"), nullptr);
}

TEST_F(RecomputeTeardownLifetimeTest, sealedOwnerAdmissionDoesNotUseAnUnpinnedDocument)
{
    for (const bool duringStable : {false, true}) {
        SCOPED_TRACE(duringStable);
        auto* caller = createDocument("TeardownSealCaller");
        auto* first = createDocument("TeardownSealFirst");
        auto* second = createDocument("TeardownSealSecond");
        ASSERT_NE(caller, nullptr);
        ASSERT_NE(first, nullptr);
        ASSERT_NE(second, nullptr);
        auto gate = Internal::documentConstructionGateForTesting(*second);
        ASSERT_TRUE(gate);
        const auto unseal = qScopeGuard([gate] {
            std::lock_guard lock(gate->mutex);
            gate->sealed = false;
        });
        const auto seal = [gate] {
            std::lock_guard lock(gate->mutex);
            gate->sealed = true;
        };
        queueTeardownRemoval(*first);
        auto* pending = queueTeardownRemoval(*second);
        fastsignals::scoped_connection deletion = first->signalDeletedObject.connect(
            [&](const DocumentObject&) { if (!duringStable) seal(); });
        fastsignals::scoped_connection publication = first->signalBecameStable.connect(
            [&](const Document&) { if (duringStable) seal(); });
        EXPECT_NO_THROW(TeardownAccess::finalizeTeardown(*caller));
        EXPECT_EQ(second->getObject("Pending"), duringStable ? nullptr : pending);
        EXPECT_FALSE(second->getMutationReadiness().recomputing);
        std::lock_guard lock(gate->mutex);
        EXPECT_EQ(gate->activeAccesses, 0);
    }
}

TEST_F(RecomputeTeardownLifetimeTest,
       pausedTeardownAfterListCaptureSkipsGuiClosedForeignDocument)
{
    ScopedTeardownGuiDispatcher guiDispatcher;

    auto* docA = createDocument("TeardownPausedA");
    auto* docB = createDocument("TeardownClosedB");
    ASSERT_NE(docA, nullptr);
    ASSERT_NE(docB, nullptr);
    ASSERT_NE(docA->executionLane(), nullptr);
    ASSERT_NE(docB->executionLane(), nullptr);

    const std::string docBName = docB->getName();
    const auto docBIdentityBefore = GetApplication().collaborationRegistry().identity(*docB);
    ASSERT_TRUE(docBIdentityBefore.has_value());

    auto* featureA = docA->addObject<FeatureTest>("FeatureA");
    ASSERT_NE(featureA, nullptr);
    {
        auto initial = submitLaneRecompute(*docA, "teardown-initial-settle");
        const auto deadline = std::chrono::steady_clock::now() + kTimeout;
        while (!initial.status().terminal()) {
            ASSERT_LT(std::chrono::steady_clock::now(), deadline);
            MainThreadSignalConfig::serviceMarshalledTasks(std::chrono::milliseconds(2));
        }
        ASSERT_EQ(initial.status().state, DocumentCommandState::Completed);
    }
    featureA->touch();

    std::atomic<int> docAStableCalls {0};
    ::fastsignals::scoped_connection stableConn = docA->signalBecameStable.connect(
        [&](const Document&) { docAStableCalls.fetch_add(1, std::memory_order_release); });

    ScopedTeardownCapturePause pause(*docA);
    auto command = submitLaneRecompute(*docA, "teardown-gui-close-foreign");

    const auto captureDeadline = std::chrono::steady_clock::now() + kTimeout;
    while (!pause.isCaptured()) {
        ASSERT_LT(std::chrono::steady_clock::now(), captureDeadline)
            << "timed out waiting for teardown list capture pause";
        MainThreadSignalConfig::serviceMarshalledTasks(std::chrono::milliseconds(2));
    }

    // Close idle document B completely on the GUI thread while A is paused right
    // after capturing its teardown candidate list.
    EXPECT_TRUE(GetApplication().closeDocument(docBName.c_str()));
    EXPECT_EQ(GetApplication().getDocument(docBName.c_str()), nullptr);
    const auto docBIdentityAfter =
        GetApplication().collaborationRegistry().identity(docBIdentityBefore->instanceId);
    ASSERT_TRUE(docBIdentityAfter.has_value());
    EXPECT_EQ(docBIdentityAfter->state, DocumentLifecycleState::Closed);

    pause.release();

    const auto finishDeadline = std::chrono::steady_clock::now() + kTimeout;
    auto snapshot = command.status();
    while (!snapshot.terminal()) {
        ASSERT_LT(std::chrono::steady_clock::now(), finishDeadline)
            << "timed out waiting for A recompute teardown to complete";
        MainThreadSignalConfig::serviceMarshalledTasks(std::chrono::milliseconds(2));
        snapshot = command.status();
    }

    EXPECT_EQ(snapshot.state, DocumentCommandState::Completed) << snapshot.diagnostic;
    EXPECT_EQ(docAStableCalls.load(std::memory_order_acquire), 1);
    EXPECT_FALSE(pause.timedOut());
    EXPECT_FALSE(guiDispatcher.invokeTimedOut());
    static_cast<void>(stableConn);
}

TEST_F(RecomputeTeardownLifetimeTest, pausedTeardownWithForeignPendingRemovalSkipsGuiClosedPeerDocument)
{
    ScopedTeardownGuiDispatcher guiDispatcher;

    auto* docA = createDocument("TeardownPausedForeignA");
    auto* docPending = createDocument("TeardownPausedForeignPending");
    auto* docPeer = createDocument("TeardownPausedClosedPeer");
    auto* docLivePeer = createDocument("TeardownPausedLivePeer");
    ASSERT_NE(docA, nullptr);
    ASSERT_NE(docPending, nullptr);
    ASSERT_NE(docPeer, nullptr);
    ASSERT_NE(docLivePeer, nullptr);
    ASSERT_NE(docA->executionLane(), nullptr);
    ASSERT_NE(docPending->executionLane(), nullptr);
    ASSERT_NE(docPeer->executionLane(), nullptr);
    ASSERT_NE(docLivePeer->executionLane(), nullptr);

    const std::string docPeerName = docPeer->getName();
    const std::string docLivePeerName = docLivePeer->getName();
    const auto docPeerIdentityBefore = GetApplication().collaborationRegistry().identity(*docPeer);
    ASSERT_TRUE(docPeerIdentityBefore.has_value());

    auto* featureA = docA->addObject<FeatureTest>("FeatureA");
    auto* pendingObj = docPending->addObject<FeatureTest>("PendingObj");
    ASSERT_NE(featureA, nullptr);
    ASSERT_NE(pendingObj, nullptr);
    {
        auto initial = submitLaneRecompute(*docA, "teardown-foreign-initial-settle");
        const auto deadline = std::chrono::steady_clock::now() + kTimeout;
        while (!initial.status().terminal()) {
            ASSERT_LT(std::chrono::steady_clock::now(), deadline);
            MainThreadSignalConfig::serviceMarshalledTasks(std::chrono::milliseconds(2));
        }
        ASSERT_EQ(initial.status().state, DocumentCommandState::Completed);
    }
    featureA->touch();
    pendingObj->setStatus(ObjectStatus::PendingRecompute, true);
    docPending->removeObject(pendingObj);
    pendingObj->setStatus(ObjectStatus::PendingRecompute, false);
    ASSERT_TRUE(docPending->getMutationReadiness().pendingRemoval);

    std::atomic<int> docAStableCalls {0};
    std::atomic<int> docPendingDeletedCalls {0};
    std::atomic<int> docPendingStableCalls {0};
    std::atomic<bool> livePeerProtectedDuringDeletion {false};
    std::atomic<bool> livePeerCloseRejectedDuringDeletion {false};
    std::atomic<bool> livePeerReadyDuringStable {false};
    std::atomic<bool> livePeerCloseRejectedDuringStable {false};
    std::thread::id pendingDeletedThread {};
    ::fastsignals::scoped_connection aStableConn = docA->signalBecameStable.connect(
        [&](const Document&) { docAStableCalls.fetch_add(1, std::memory_order_release); }
    );
    ::fastsignals::scoped_connection pendingDeletedConn = docPending->signalDeletedObject.connect(
        [&](const DocumentObject&) {
            pendingDeletedThread = std::this_thread::get_id();
            const auto readiness = docLivePeer->getMutationReadiness();
            livePeerProtectedDuringDeletion.store(
                readiness.recomputing && !readiness.ready,
                std::memory_order_release
            );
            livePeerCloseRejectedDuringDeletion.store(
                !GetApplication().closeDocument(docLivePeerName.c_str()),
                std::memory_order_release
            );
            docPendingDeletedCalls.fetch_add(1, std::memory_order_release);
        }
    );
    ::fastsignals::scoped_connection pendingStableConn = docPending->signalBecameStable.connect(
        [&](const Document&) {
            livePeerReadyDuringStable.store(
                docLivePeer->getMutationReadiness().ready,
                std::memory_order_release
            );
            livePeerCloseRejectedDuringStable.store(
                !GetApplication().closeDocument(docLivePeerName.c_str()),
                std::memory_order_release
            );
            docPendingStableCalls.fetch_add(1, std::memory_order_release);
        }
    );

    ScopedTeardownCapturePause pause(*docA);
    auto command = submitLaneRecompute(*docA, "teardown-foreign-gui-close-peer");

    const auto captureDeadline = std::chrono::steady_clock::now() + kTimeout;
    while (!pause.isCaptured()) {
        ASSERT_LT(std::chrono::steady_clock::now(), captureDeadline)
            << "timed out waiting for teardown list capture pause";
        MainThreadSignalConfig::serviceMarshalledTasks(std::chrono::milliseconds(2));
    }

    // Close idle peer document on the GUI thread right after list capture,
    // while docPending still has a queued pending removal that will trigger
    // pass-2 peer admission after docA resumes.
    EXPECT_TRUE(GetApplication().closeDocument(docPeerName.c_str()));
    EXPECT_EQ(GetApplication().getDocument(docPeerName.c_str()), nullptr);
    const auto docPeerIdentityAfter = GetApplication().collaborationRegistry().identity(
        docPeerIdentityBefore->instanceId
    );
    ASSERT_TRUE(docPeerIdentityAfter.has_value());
    EXPECT_EQ(docPeerIdentityAfter->state, DocumentLifecycleState::Closed);

    pause.release();

    const auto finishDeadline = std::chrono::steady_clock::now() + kTimeout;
    auto snapshot = command.status();
    while (!snapshot.terminal()) {
        ASSERT_LT(std::chrono::steady_clock::now(), finishDeadline)
            << "timed out waiting for A recompute teardown to complete";
        MainThreadSignalConfig::serviceMarshalledTasks(std::chrono::milliseconds(2));
        snapshot = command.status();
    }

    EXPECT_EQ(snapshot.state, DocumentCommandState::Completed) << snapshot.diagnostic;
    EXPECT_EQ(docPending->getObject("PendingObj"), nullptr);
    EXPECT_TRUE(docPending->getMutationReadiness().ready);
    EXPECT_EQ(docPendingDeletedCalls.load(std::memory_order_acquire), 1);
    EXPECT_EQ(pendingDeletedThread, std::this_thread::get_id());
    EXPECT_TRUE(livePeerProtectedDuringDeletion.load(std::memory_order_acquire));
    EXPECT_TRUE(livePeerCloseRejectedDuringDeletion.load(std::memory_order_acquire));
    EXPECT_TRUE(livePeerReadyDuringStable.load(std::memory_order_acquire));
    EXPECT_TRUE(livePeerCloseRejectedDuringStable.load(std::memory_order_acquire));
    EXPECT_EQ(docPendingStableCalls.load(std::memory_order_acquire), 1);
    EXPECT_EQ(docAStableCalls.load(std::memory_order_acquire), 1);
    EXPECT_TRUE(GetApplication().closeDocument(docLivePeerName.c_str()));
    EXPECT_FALSE(pause.timedOut());
    EXPECT_FALSE(guiDispatcher.invokeTimedOut());
    static_cast<void>(aStableConn);
    static_cast<void>(pendingDeletedConn);
    static_cast<void>(pendingStableConn);
}
#endif

TEST_F(RecomputeTeardownLifetimeTest,
       foreignRemovalObserverFailureRetainsObjectForRetry)
{
    for (int failure = 0; failure != 3; ++failure) {
        SCOPED_TRACE(failure);
        auto* caller = createDocument("TeardownRetryCaller");
        auto* foreign = createDocument("TeardownRetryForeign");
        ASSERT_NE(caller, nullptr);
        ASSERT_NE(foreign, nullptr);
        auto* pending = foreign->addObject<FeatureTest>("Pending");
        ASSERT_NE(pending, nullptr);
        pending->setStatus(ObjectStatus::PendingRecompute, true);
        foreign->removeObject(pending);
        pending->setStatus(ObjectStatus::PendingRecompute, false);

        fastsignals::scoped_connection observer = foreign->signalDeletedObject.connect(
            [failure](const DocumentObject&) {
                if (failure == 0) throw Base::RuntimeError("retryable deletion observer");
                if (failure == 1) throw std::runtime_error("retryable deletion observer");
                throw 17;
            });
        EXPECT_NO_THROW(caller->recompute());
        EXPECT_EQ(foreign->getObject("Pending"), pending);
        EXPECT_FALSE(pending->testStatus(ObjectStatus::Remove));
        EXPECT_TRUE(foreign->getMutationReadiness().pendingRemoval);
        EXPECT_FALSE(foreign->getMutationReadiness().recomputing);

        observer.disconnect();
        EXPECT_NO_THROW(caller->recompute());
        EXPECT_EQ(foreign->getObject("Pending"), nullptr);
        EXPECT_FALSE(foreign->getMutationReadiness().pendingRemoval);
        EXPECT_TRUE(foreign->getMutationReadiness().ready);
    }
}

TEST_F(RecomputeTeardownLifetimeTest, externalOwnerWaitDrainsCallbacksAndRejectsOtherThreads)
{
    auto* document = createDocument("TeardownExternalWait");
    ASSERT_NE(document, nullptr);
    auto* lane = document->executionLane();
    ASSERT_NE(lane, nullptr);
    EXPECT_THROW(lane->waitForExternalWork([] { return true; }, {}), Base::RuntimeError);

    lane->beginRecoverySnapshotOwnerWork();
    EXPECT_TRUE(lane->hasActiveOwnerWork());
    lane->endRecoverySnapshotOwnerWork();

    for (const auto& wakeup : {std::shared_ptr<std::atomic<bool>> {},
                              std::make_shared<std::atomic<bool>>(false)}) {
        auto ready = std::make_shared<std::atomic<bool>>(false);
        auto entered = std::make_shared<std::promise<void>>();
        auto started = entered->get_future();
        struct ReleaseWait
        {
            std::shared_ptr<std::atomic<bool>> ready;
            DocumentExecutionLane& lane;
            ~ReleaseWait()
            {
                ready->store(true, std::memory_order_release);
                lane.notifyWorkAvailable();
            }
        } release {ready, *lane};
        auto owner = lane->postToOwner([ready, entered, wakeup, lane] {
            entered->set_value();
            lane->waitForExternalWork(
                [ready] { return ready->load(std::memory_order_acquire); }, wakeup);
        });
        ASSERT_EQ(started.wait_for(kTimeout), std::future_status::ready);
        EXPECT_TRUE(lane->hasActiveOwnerWork());
        auto callback = lane->postToOwner([ready] { ready->store(true, std::memory_order_release); });
        ASSERT_EQ(callback.wait_for(kTimeout), std::future_status::ready);
        EXPECT_NO_THROW(callback.get());
        ASSERT_EQ(owner.wait_for(kTimeout), std::future_status::ready);
        EXPECT_NO_THROW(owner.get());
    }
}

TEST_F(RecomputeTeardownLifetimeTest,
       foreignPendingRemovalAndStableNotificationRunOnForeignOwnerThread)
{
    auto* docA = createDocument("TeardownOwnerA");
    auto* docB = createDocument("TeardownOwnerB");
    ASSERT_NE(docA, nullptr);
    ASSERT_NE(docB, nullptr);
    ASSERT_NE(docA->executionLane(), nullptr);
    ASSERT_NE(docB->executionLane(), nullptr);
    ASSERT_NE(docA->executionLane()->ownerThreadId(), docB->executionLane()->ownerThreadId());

    auto* pending = docB->addObject<FeatureTest>("PendingRemoval");
    ASSERT_NE(pending, nullptr);
    pending->setStatus(ObjectStatus::PendingRecompute, true);
    docB->removeObject(pending);
    pending->setStatus(ObjectStatus::PendingRecompute, false);
    ASSERT_TRUE(docB->getMutationReadiness().pendingRemoval);

    std::atomic<int> bDeletedCalls {0};
    std::atomic<int> bStableCalls {0};
    std::atomic<int> aStableCalls {0};
    std::thread::id bDeletedThread {};
    std::thread::id bStableThread {};
    std::thread::id aStableThread {};

    ::fastsignals::scoped_connection bDeletedConn = docB->signalDeletedObject.connect(
        [&](const DocumentObject&) {
            bDeletedThread = std::this_thread::get_id();
            bDeletedCalls.fetch_add(1, std::memory_order_release);
        });
    ::fastsignals::scoped_connection bStableConn = docB->signalBecameStable.connect(
        [&](const Document&) {
            bStableThread = std::this_thread::get_id();
            bStableCalls.fetch_add(1, std::memory_order_release);
        });
    ::fastsignals::scoped_connection aStableConn = docA->signalBecameStable.connect(
        [&](const Document&) {
            aStableThread = std::this_thread::get_id();
            aStableCalls.fetch_add(1, std::memory_order_release);
        });

    EXPECT_NO_THROW(docA->recompute());

    EXPECT_EQ(docB->getObject("PendingRemoval"), nullptr);
    EXPECT_FALSE(docB->getMutationReadiness().pendingRemoval);
    EXPECT_TRUE(docB->getMutationReadiness().ready);
    EXPECT_EQ(bDeletedCalls.load(std::memory_order_acquire), 1);
    EXPECT_EQ(bStableCalls.load(std::memory_order_acquire), 1);
    EXPECT_EQ(aStableCalls.load(std::memory_order_acquire), 1);
    EXPECT_EQ(bDeletedThread, docB->executionLane()->ownerThreadId());
    EXPECT_EQ(bStableThread, docB->executionLane()->ownerThreadId());
    EXPECT_EQ(aStableThread, docA->executionLane()->ownerThreadId());

    static_cast<void>(bDeletedConn);
    static_cast<void>(bStableConn);
    static_cast<void>(aStableConn);
}

TEST_F(RecomputeTeardownLifetimeTest,
       laneRecomputeDrainsForeignPendingRemovalOnForeignOwnerThread)
{
    auto* docA = createDocument("TeardownLaneA");
    auto* docB = createDocument("TeardownLaneB");
    ASSERT_NE(docA, nullptr);
    ASSERT_NE(docB, nullptr);
    ASSERT_NE(docA->executionLane(), nullptr);
    ASSERT_NE(docB->executionLane(), nullptr);
    ASSERT_NE(docA->executionLane()->ownerThreadId(), docB->executionLane()->ownerThreadId());

    auto* featureA = docA->addObject<FeatureTest>("FeatureA");
    ASSERT_NE(featureA, nullptr);
    ASSERT_EQ(docA->recomputeAsync()->wait(kTimeout).state, DocumentRecomputeState::Completed);
    featureA->touch();

    auto* pending = docB->addObject<FeatureTest>("PendingRemoval");
    ASSERT_NE(pending, nullptr);
    pending->setStatus(ObjectStatus::PendingRecompute, true);
    docB->removeObject(pending);
    pending->setStatus(ObjectStatus::PendingRecompute, false);
    ASSERT_TRUE(docB->getMutationReadiness().pendingRemoval);

    std::atomic<int> bDeletedCalls {0};
    std::atomic<int> bStableCalls {0};
    std::atomic<int> aStableCalls {0};
    std::thread::id bDeletedThread {};
    std::thread::id bStableThread {};
    std::thread::id aStableThread {};

    ::fastsignals::scoped_connection bDeletedConn = docB->signalDeletedObject.connect(
        [&](const DocumentObject&) {
            bDeletedThread = std::this_thread::get_id();
            bDeletedCalls.fetch_add(1, std::memory_order_release);
        });
    ::fastsignals::scoped_connection bStableConn = docB->signalBecameStable.connect(
        [&](const Document&) {
            bStableThread = std::this_thread::get_id();
            bStableCalls.fetch_add(1, std::memory_order_release);
        });
    ::fastsignals::scoped_connection aStableConn = docA->signalBecameStable.connect(
        [&](const Document&) {
            aStableThread = std::this_thread::get_id();
            aStableCalls.fetch_add(1, std::memory_order_release);
        });

    auto command = submitLaneRecompute(*docA, "lane-drains-foreign-pending");
    CommandDrain drain {command};
    const auto snapshot = waitForLaneCommand(command);
    static_cast<void>(drain);

    EXPECT_EQ(snapshot.state, DocumentCommandState::Completed) << snapshot.diagnostic;
    EXPECT_EQ(docB->getObject("PendingRemoval"), nullptr);
    EXPECT_FALSE(docB->getMutationReadiness().pendingRemoval);
    EXPECT_TRUE(docB->getMutationReadiness().ready);
    EXPECT_EQ(bDeletedCalls.load(std::memory_order_acquire), 1);
    EXPECT_EQ(bStableCalls.load(std::memory_order_acquire), 1);
    EXPECT_EQ(aStableCalls.load(std::memory_order_acquire), 1);
    EXPECT_EQ(bDeletedThread, docB->executionLane()->ownerThreadId());
    EXPECT_EQ(bStableThread, docB->executionLane()->ownerThreadId());
    EXPECT_EQ(aStableThread, docA->executionLane()->ownerThreadId());

    static_cast<void>(bDeletedConn);
    static_cast<void>(bStableConn);
    static_cast<void>(aStableConn);
}

TEST_F(RecomputeTeardownLifetimeTest,
       concurrentTeardownAndForeignOpenCloseStressCompletesSafely)
{
    auto* docA = createDocument("TeardownStressA");
    ASSERT_NE(docA, nullptr);
    ASSERT_NE(docA->executionLane(), nullptr);
    auto* featureA = docA->addObject<FeatureTest>("FeatureA");
    ASSERT_NE(featureA, nullptr);
    ASSERT_EQ(docA->recomputeAsync()->wait(kTimeout).state, DocumentRecomputeState::Completed);

    constexpr int iterations = 20;
    std::vector<std::string> foreignNames;
    foreignNames.reserve(iterations);
    for (int i = 0; i < iterations; ++i) {
        auto* foreign = createDocument("TeardownChurn");
        ASSERT_NE(foreign, nullptr);
        foreignNames.emplace_back(foreign->getName());
    }

    // Trigger each foreign close right as docA finishes signalRecomputed and
    // enters finalizeCollaborationRecomputeTeardown(), so closeDocument() races
    // directly against teardown list capture, pinning, and cleanup (outside
    // commit postconditions).
    struct TeardownRaceState
    {
        std::mutex mutex;
        std::condition_variable changed;
        int readyRound {0};
        bool finished {false};
    };
    auto race = std::make_shared<TeardownRaceState>();
    ::fastsignals::scoped_connection recomputedConn = docA->signalRecomputed.connect(
        [race](const Document&, const std::vector<DocumentObject*>&) {
            {
                std::lock_guard<std::mutex> lock(race->mutex);
                ++race->readyRound;
            }
            race->changed.notify_all();
        });

    std::atomic<int> completedRecomputes {0};
    std::string workerError;
    std::thread recomputeWorker([&] {
        try {
            for (int i = 0; i < iterations; ++i) {
                docA->executionLane()->dispatchToOwner([featureA] { featureA->touch(); });
                auto command = submitLaneRecompute(*docA, "teardown-stress");
                const auto snapshot = waitForLaneCommand(command);
                if (snapshot.state != DocumentCommandState::Completed) {
                    workerError = "recompute failed: " + snapshot.diagnostic;
                    break;
                }
                completedRecomputes.fetch_add(1, std::memory_order_release);
            }
        }
        catch (const std::exception& error) {
            workerError = error.what();
        }
        catch (...) {
            workerError = "unknown exception";
        }
        {
            std::lock_guard<std::mutex> lock(race->mutex);
            race->finished = true;
        }
        race->changed.notify_all();
    });
    struct ThreadJoiner
    {
        std::thread& thread;
        ~ThreadJoiner()
        {
            if (thread.joinable()) {
                thread.join();
            }
        }
    } joinWorker {recomputeWorker};

    int closedCount = 0;
    for (int round = 1; round <= iterations; ++round) {
        {
            std::unique_lock<std::mutex> lock(race->mutex);
            ASSERT_TRUE(race->changed.wait_for(lock, kTimeout, [&] {
                return race->readyRound >= round || race->finished;
            }));
            if (race->finished && race->readyRound < round) {
                break;
            }
        }
        const std::string& targetName = foreignNames[static_cast<std::size_t>(round - 1)];
        const auto closeDeadline = std::chrono::steady_clock::now() + kTimeout;
        while (GetApplication().getDocument(targetName.c_str()) != nullptr) {
            ASSERT_LT(std::chrono::steady_clock::now(), closeDeadline)
                << "foreign document close remained blocked";
            bool closed = false;
            try {
                closed = GetApplication().closeDocument(targetName.c_str());
            }
            catch (const Base::RuntimeError&) {
                closed = false;
            }
            if (closed) {
                break;
            }
            std::this_thread::yield();
        }
        ++closedCount;
    }
    recomputeWorker.join();
    static_cast<void>(joinWorker);
    static_cast<void>(recomputedConn);

    EXPECT_TRUE(workerError.empty()) << workerError;
    EXPECT_EQ(completedRecomputes.load(std::memory_order_acquire), iterations);
    EXPECT_EQ(closedCount, iterations);
}

#if defined(FREECAD_DOCUMENTFILEWRITER_TEST_API)
namespace {

struct DualTeardownBarrierState
{
    const Document* first {nullptr};
    const Document* second {nullptr};
    std::mutex mutex;
    std::condition_variable changed;
    bool firstArrived {false};
    bool secondArrived {false};
    bool timedOut {false};
};

struct DualTeardownBarrierSlot
{
    std::mutex mutex;
    std::shared_ptr<DualTeardownBarrierState> state;
};

DualTeardownBarrierSlot& dualTeardownBarrierSlot()
{
    static auto* slot = new DualTeardownBarrierSlot();
    return *slot;
}

void dualTeardownBarrierTrampoline(const Document& document)
{
    std::shared_ptr<DualTeardownBarrierState> state;
    {
        std::lock_guard<std::mutex> lock(dualTeardownBarrierSlot().mutex);
        state = dualTeardownBarrierSlot().state;
    }
    if (!state || (&document != state->first && &document != state->second)) {
        return;
    }
    std::unique_lock<std::mutex> lock(state->mutex);
    if (&document == state->first) {
        state->firstArrived = true;
    }
    else {
        state->secondArrived = true;
    }
    state->changed.notify_all();
    if (!state->changed.wait_for(lock, kTimeout, [&] {
            return state->firstArrived && state->secondArrived;
        })) {
        state->timedOut = true;
    }
}

class ScopedDualTeardownBarrier
{
public:
    ScopedDualTeardownBarrier(const Document& first, const Document& second)
        : _state(std::make_shared<DualTeardownBarrierState>())
    {
        _state->first = &first;
        _state->second = &second;
        {
            std::lock_guard<std::mutex> lock(dualTeardownBarrierSlot().mutex);
            dualTeardownBarrierSlot().state = _state;
        }
        Internal::setDocumentRecomputeTeardownListCaptureHookForTesting(
            &dualTeardownBarrierTrampoline);
    }

    ~ScopedDualTeardownBarrier()
    {
        {
            std::lock_guard<std::mutex> lock(_state->mutex);
            _state->firstArrived = true;
            _state->secondArrived = true;
        }
        _state->changed.notify_all();
        Internal::setDocumentRecomputeTeardownListCaptureHookForTesting(nullptr);
        std::lock_guard<std::mutex> lock(dualTeardownBarrierSlot().mutex);
        if (dualTeardownBarrierSlot().state == _state) {
            dualTeardownBarrierSlot().state.reset();
        }
    }

    ScopedDualTeardownBarrier(const ScopedDualTeardownBarrier&) = delete;
    ScopedDualTeardownBarrier& operator=(const ScopedDualTeardownBarrier&) = delete;

    [[nodiscard]] bool timedOut() const
    {
        std::lock_guard<std::mutex> lock(_state->mutex);
        return _state->timedOut;
    }

private:
    std::shared_ptr<DualTeardownBarrierState> _state;
};

}  // namespace

TEST_F(RecomputeTeardownLifetimeTest,
       concurrentTeardownOnTwoDocumentsWithPendingRemovalsDoesNotDeadlock)
{
    auto* docA = createDocument("TeardownDualA");
    auto* docB = createDocument("TeardownDualB");
    ASSERT_NE(docA, nullptr);
    ASSERT_NE(docB, nullptr);
    ASSERT_NE(docA->executionLane(), nullptr);
    ASSERT_NE(docB->executionLane(), nullptr);

    auto* pendingA = docA->addObject<FeatureTest>("PendingA");
    auto* pendingB = docB->addObject<FeatureTest>("PendingB");
    ASSERT_NE(pendingA, nullptr);
    ASSERT_NE(pendingB, nullptr);
    pendingA->setStatus(ObjectStatus::PendingRecompute, true);
    docA->removeObject(pendingA);
    pendingA->setStatus(ObjectStatus::PendingRecompute, false);
    pendingB->setStatus(ObjectStatus::PendingRecompute, true);
    docB->removeObject(pendingB);
    pendingB->setStatus(ObjectStatus::PendingRecompute, false);

    std::atomic<int> aStableCalls {0};
    std::atomic<int> bStableCalls {0};
    std::thread::id aDeletedThread {};
    std::thread::id bDeletedThread {};
    std::thread::id aStableThread {};
    std::thread::id bStableThread {};

    ::fastsignals::scoped_connection aDelConn = docA->signalDeletedObject.connect(
        [&](const DocumentObject&) { aDeletedThread = std::this_thread::get_id(); });
    ::fastsignals::scoped_connection bDelConn = docB->signalDeletedObject.connect(
        [&](const DocumentObject&) { bDeletedThread = std::this_thread::get_id(); });
    ::fastsignals::scoped_connection aStableConn = docA->signalBecameStable.connect(
        [&](const Document&) {
            aStableThread = std::this_thread::get_id();
            aStableCalls.fetch_add(1, std::memory_order_release);
        });
    ::fastsignals::scoped_connection bStableConn = docB->signalBecameStable.connect(
        [&](const Document&) {
            bStableThread = std::this_thread::get_id();
            bStableCalls.fetch_add(1, std::memory_order_release);
        });

    ScopedDualTeardownBarrier barrier(*docA, *docB);
    std::string errorA;
    std::string errorB;
    std::thread threadA([&] {
        try {
            docA->recompute();
        }
        catch (const std::exception& error) {
            errorA = error.what();
        }
    });
    std::thread threadB([&] {
        try {
            docB->recompute();
        }
        catch (const std::exception& error) {
            errorB = error.what();
        }
    });

    threadA.join();
    threadB.join();

    EXPECT_TRUE(errorA.empty()) << errorA;
    EXPECT_TRUE(errorB.empty()) << errorB;
    EXPECT_FALSE(barrier.timedOut());
    EXPECT_EQ(docA->getObject("PendingA"), nullptr);
    EXPECT_EQ(docB->getObject("PendingB"), nullptr);
    EXPECT_TRUE(docA->getMutationReadiness().ready);
    EXPECT_TRUE(docB->getMutationReadiness().ready);
    EXPECT_EQ(aStableCalls.load(std::memory_order_acquire), 1);
    EXPECT_EQ(bStableCalls.load(std::memory_order_acquire), 1);
    EXPECT_EQ(aDeletedThread, docA->executionLane()->ownerThreadId());
    EXPECT_EQ(bDeletedThread, docB->executionLane()->ownerThreadId());
    EXPECT_EQ(aStableThread, docA->executionLane()->ownerThreadId());
    EXPECT_EQ(bStableThread, docB->executionLane()->ownerThreadId());

    static_cast<void>(aDelConn);
    static_cast<void>(bDelConn);
    static_cast<void>(aStableConn);
    static_cast<void>(bStableConn);
}
#endif

TEST_F(RecomputeTeardownLifetimeTest, busyForeignDocumentDoesNotStallRecomputeTeardown)
{
    auto* docA = createDocument("TeardownBusyForeignA");
    auto* docB = createDocument("TeardownBusyForeignB");
    ASSERT_NE(docA, nullptr);
    ASSERT_NE(docB, nullptr);
    ASSERT_NE(docA->executionLane(), nullptr);
    ASSERT_NE(docB->executionLane(), nullptr);

    auto* featureA = docA->addObject<FeatureTest>("FeatureA");
    ASSERT_NE(featureA, nullptr);
    ASSERT_EQ(docA->recomputeAsync()->wait(kTimeout).state, DocumentRecomputeState::Completed);
    featureA->touch();

    struct BusyGate
    {
        std::mutex mutex;
        std::condition_variable changed;
        bool entered {false};
        bool release {false};
    };
    auto gate = std::make_shared<BusyGate>();

    std::thread holdForeign([docB, gate] {
        static_cast<void>(docB->collaborationService().serializeCompatibilityCallback([gate] {
            std::unique_lock<std::mutex> lock(gate->mutex);
            gate->entered = true;
            gate->changed.notify_all();
            gate->changed.wait_for(lock, kTimeout, [&] { return gate->release; });
        }));
    });
    struct ReleaseForeign
    {
        std::shared_ptr<BusyGate> gate;
        std::thread& worker;
        ~ReleaseForeign()
        {
            {
                std::lock_guard<std::mutex> lock(gate->mutex);
                gate->release = true;
            }
            gate->changed.notify_all();
            if (worker.joinable()) {
                worker.join();
            }
        }
    } releaseGuard {gate, holdForeign};

    {
        std::unique_lock<std::mutex> lock(gate->mutex);
        ASSERT_TRUE(gate->changed.wait_for(lock, kTimeout, [&] { return gate->entered; }));
    }

    std::atomic<int> aStableCalls {0};
    ::fastsignals::scoped_connection aStableConn = docA->signalBecameStable.connect(
        [&](const Document&) { aStableCalls.fetch_add(1, std::memory_order_release); });

    auto command = submitLaneRecompute(*docA, "teardown-with-busy-foreign");
    CommandDrain drain {command};
    const auto snapshot = waitForLaneCommand(command);
    static_cast<void>(drain);

    EXPECT_EQ(snapshot.state, DocumentCommandState::Completed) << snapshot.diagnostic;
    EXPECT_EQ(aStableCalls.load(std::memory_order_acquire), 1);
    EXPECT_TRUE(docA->getMutationReadiness().ready);
    static_cast<void>(aStableConn);
    static_cast<void>(releaseGuard);
}

TEST_F(RecomputeTeardownLifetimeTest,
       recomputingDocumentTeardownSkipsGroupedParticipantDuringNotificationReplay)
{
    QTemporaryDir tempDir;
    ASSERT_TRUE(tempDir.isValid());

    auto* docA = createDocument("TeardownReplaySkipA");
    auto* docObserver = createDocument("TeardownReplayObserver");
    auto* docSource = createDocument("TeardownReplaySource");
    auto* docForeign = createDocument("TeardownReplayForeign");
    ASSERT_NE(docA, nullptr);
    ASSERT_NE(docObserver, nullptr);
    ASSERT_NE(docSource, nullptr);
    ASSERT_NE(docForeign, nullptr);
    ASSERT_NE(docA->executionLane(), nullptr);
    ASSERT_NE(docObserver->executionLane(), nullptr);
    ASSERT_NE(docSource->executionLane(), nullptr);
    ASSERT_NE(docForeign->executionLane(), nullptr);

    const std::string sourceName = docSource->getName();
    const std::string foreignName = docForeign->getName();
    struct CloseSavedDocs
    {
        std::string foreign;
        std::string source;
        ~CloseSavedDocs()
        {
            if (!foreign.empty() && GetApplication().getDocument(foreign.c_str())) {
                GetApplication().closeDocument(foreign.c_str());
            }
            if (!source.empty() && GetApplication().getDocument(source.c_str())) {
                GetApplication().closeDocument(source.c_str());
            }
        }
    } closeSavedDocs {foreignName, sourceName};

    auto* target = docSource->addObject<FeatureTest>("Target");
    ASSERT_NE(target, nullptr);
    target->Label.setValue("Before");
    ASSERT_EQ(docSource->recomputeAsync()->wait(kTimeout).state, DocumentRecomputeState::Completed);

    const std::string sourcePath = tempDir.filePath(QStringLiteral("source.FCStd")).toStdString();
    const std::string foreignPath = tempDir.filePath(QStringLiteral("foreign.FCStd")).toStdString();
    ASSERT_TRUE(docSource->saveAs(sourcePath.c_str()));
    ASSERT_TRUE(docForeign->saveAs(foreignPath.c_str()));

    auto* dependent = docForeign->addObject<FeatureTest>("Dependent");
    ASSERT_NE(dependent, nullptr);
    dependent->setExpression(
        ObjectIdentifier::parse(dependent, "Float"),
        Expression::parse(dependent, sourceName + "#<<Before>>.Float + 1"));
    ASSERT_EQ(docForeign->recomputeAsync()->wait(kTimeout).state,
              DocumentRecomputeState::Completed);

    auto* featureA = docA->addObject<FeatureTest>("FeatureA");
    ASSERT_NE(featureA, nullptr);
    ASSERT_EQ(docA->recomputeAsync()->wait(kTimeout).state, DocumentRecomputeState::Completed);

    // Queue a pending removal on an idle peer so its signalDeletedObject runs
    // inside docA's finalizeCollaborationRecomputeTeardown() while admitted
    // foreign documents still hold elevated collaborationRecomputeTeardownDepth.
    auto* pendingObs = docObserver->addObject<FeatureTest>("PendingObserver");
    ASSERT_NE(pendingObs, nullptr);
    pendingObs->setStatus(ObjectStatus::PendingRecompute, true);
    docObserver->removeObject(pendingObs);
    pendingObs->setStatus(ObjectStatus::PendingRecompute, false);

    // Public stable-read boundary must observe pending removals via atomic pendingRemoveQueued.
    EXPECT_THROW(
        static_cast<void>(docObserver->collaborationService().captureSemanticRevisions({})),
        Base::RuntimeError);

    std::atomic<bool> triggeredDuringReplay {false};
    std::atomic<bool> foreignLaneIdleDuringReplay {false};
    std::atomic<bool> recomputeCompletedDuringReplay {false};
    std::atomic<int> observerDeletedCalls {0};
    std::atomic<bool> foreignReplayDuringTeardown {false};
    std::atomic<bool> foreignRecomputingDuringTeardown {false};

    ::fastsignals::scoped_connection obsDelConn = docObserver->signalDeletedObject.connect(
        [&](const DocumentObject&) {
            const auto readiness = docForeign->getMutationReadiness();
            foreignReplayDuringTeardown.store(readiness.notificationReplay,
                                              std::memory_order_release);
            foreignRecomputingDuringTeardown.store(readiness.recomputing,
                                                   std::memory_order_release);
            observerDeletedCalls.fetch_add(1, std::memory_order_release);
        });
    ::fastsignals::scoped_connection foreignChangedConn = docForeign->signalChangedObject.connect(
        [&](const DocumentObject&, const Property&) {
            if (!docForeign->getMutationReadiness().notificationReplay) {
                return;
            }
            if (triggeredDuringReplay.exchange(true, std::memory_order_acq_rel)) {
                return;
            }
            foreignLaneIdleDuringReplay.store(docForeign->executionLane()->isIdle(),
                                              std::memory_order_release);
            docA->executionLane()->dispatchToOwner([featureA] { featureA->touch(); });
            auto command = submitLaneRecompute(*docA, "teardown-during-foreign-replay");
            CommandDrain drain {command};
            const auto snapshot = waitForLaneCommand(command);
            static_cast<void>(drain);
            recomputeCompletedDuringReplay.store(snapshot.state == DocumentCommandState::Completed,
                                                 std::memory_order_release);
        });

    const auto commitResult = docSource->collaborationService().commitCompatibilityMutation(
        {}, [target] { target->Label.setValue("After"); });
    ASSERT_TRUE(commitResult.committed()) << commitResult.message;

    EXPECT_TRUE(triggeredDuringReplay.load(std::memory_order_acquire));
    EXPECT_TRUE(foreignLaneIdleDuringReplay.load(std::memory_order_acquire));
    EXPECT_TRUE(recomputeCompletedDuringReplay.load(std::memory_order_acquire));
    EXPECT_EQ(observerDeletedCalls.load(std::memory_order_acquire), 1);
    EXPECT_TRUE(foreignReplayDuringTeardown.load(std::memory_order_acquire));
    EXPECT_FALSE(foreignRecomputingDuringTeardown.load(std::memory_order_acquire));
    EXPECT_EQ(docObserver->getObject("PendingObserver"), nullptr);
    EXPECT_TRUE(docA->getMutationReadiness().ready);
    EXPECT_TRUE(docObserver->getMutationReadiness().ready);
    EXPECT_NO_THROW(
        static_cast<void>(docObserver->collaborationService().captureSemanticRevisions({})));

    static_cast<void>(obsDelConn);
    static_cast<void>(foreignChangedConn);
    static_cast<void>(closeSavedDocs);
}

TEST_F(RecomputeTeardownLifetimeTest,
       concurrentSaveAndGetDocumentByPathSynchronizesDocFileMap)
{
    QTemporaryDir tempDir;
    ASSERT_TRUE(tempDir.isValid());

    auto* docSave = createDocument("DocFileMapSave");
    auto* docOther = createDocument("DocFileMapOther");
    ASSERT_NE(docSave, nullptr);
    ASSERT_NE(docOther, nullptr);

    const std::string savedPath = tempDir.filePath(QStringLiteral("saved.FCStd")).toStdString();
    const std::string otherPath = tempDir.filePath(QStringLiteral("other.FCStd")).toStdString();
    ASSERT_TRUE(docSave->saveAs(savedPath.c_str()));
    ASSERT_TRUE(docOther->saveAs(otherPath.c_str()));
    const std::string otherName = docOther->getName();
    ASSERT_TRUE(GetApplication().closeDocument(otherName.c_str()));

    ASSERT_EQ(GetApplication().getDocumentByPath(savedPath.c_str(),
                                                 Application::PathMatchMode::MatchAbsolute),
              docSave);

    std::atomic<bool> stopReader {false};
    int lookupCount {0};
    std::mutex readerMutex;
    std::condition_variable readerChanged;
    bool readerFinished {false};
    std::string readerError;
    std::thread reader([&] {
        const auto recordError = [&](std::string message) {
            std::lock_guard lock(readerMutex);
            readerError = std::move(message);
        };
        try {
            while (!stopReader.load(std::memory_order_acquire)) {
                auto* found = GetApplication().getDocumentByPath(
                    savedPath.c_str(), Application::PathMatchMode::MatchAbsolute);
                if (found != docSave) {
                    recordError("unexpected getDocumentByPath lookup result");
                    break;
                }
                {
                    std::lock_guard lock(readerMutex);
                    ++lookupCount;
                }
                readerChanged.notify_all();
            }
        }
        catch (const std::exception& error) {
            recordError(error.what());
        }
        catch (...) {
            recordError("unknown exception");
        }
        {
            std::lock_guard lock(readerMutex);
            readerFinished = true;
        }
        readerChanged.notify_all();
    });
    struct JoinReader
    {
        std::atomic<bool>& stop;
        std::thread& worker;
        ~JoinReader()
        {
            stop.store(true, std::memory_order_release);
            if (worker.joinable()) {
                worker.join();
            }
        }
    } joinReader {stopReader, reader};

    // A freshly created thread is not guaranteed to be scheduled before the
    // short save loop finishes. Wait for its first completed lookup so the
    // concurrency assertion below cannot fail vacuously on a loaded machine.
    {
        std::unique_lock lock(readerMutex);
        ASSERT_TRUE(readerChanged.wait_for(lock, kTimeout, [&] {
            return lookupCount > 0 || readerFinished;
        })) << "reader thread did not complete an initial lookup";
    }

    for (int i = 0; i < 10; ++i) {
        ASSERT_TRUE(docSave->save());
    }

    stopReader.store(true, std::memory_order_release);
    reader.join();
    static_cast<void>(joinReader);

    EXPECT_TRUE(readerError.empty()) << readerError;
    EXPECT_GT(lookupCount, 0);

    // Populate DocFileMap and verify openDocumentPrivate updates it under _docMapMutex.
    ASSERT_EQ(GetApplication().getDocumentByPath(savedPath.c_str(),
                                                 Application::PathMatchMode::MatchAbsolute),
              docSave);
    auto* reopened = GetApplication().openDocument(otherPath.c_str());
    ASSERT_NE(reopened, nullptr);
    const std::string reopenedName = reopened->getName();
    struct CloseReopened
    {
        std::string name;
        ~CloseReopened()
        {
            if (!name.empty() && GetApplication().getDocument(name.c_str())) {
                GetApplication().closeDocument(name.c_str());
            }
        }
    } closeReopened {reopenedName};

    EXPECT_EQ(GetApplication().getDocumentByPath(otherPath.c_str(),
                                                 Application::PathMatchMode::MatchAbsolute),
              reopened);
    const std::string savedName = docSave->getName();
    EXPECT_TRUE(GetApplication().closeDocument(savedName.c_str()));
    static_cast<void>(closeReopened);
}

TEST_F(RecomputeTeardownLifetimeTest,
       foreignTeardownDoesNotHijackSynchronousRecomputeWithPendingRemoval)
{
    auto* docA = createDocument("TeardownSyncHijackA");
    auto* docB = createDocument("TeardownSyncHijackB");
    ASSERT_NE(docA, nullptr);
    ASSERT_NE(docB, nullptr);
    ASSERT_NE(docA->executionLane(), nullptr);
    ASSERT_NE(docB->executionLane(), nullptr);

    auto* featureA = docA->addObject<FeatureTest>("FeatureA");
    auto* pendingA = docA->addObject<FeatureTest>("PendingA");
    auto* featureB = docB->addObject<FeatureTest>("FeatureB");
    ASSERT_NE(featureA, nullptr);
    ASSERT_NE(pendingA, nullptr);
    ASSERT_NE(featureB, nullptr);
    ASSERT_EQ(docA->recomputeAsync()->wait(kTimeout).state, DocumentRecomputeState::Completed);
    ASSERT_EQ(docB->recomputeAsync()->wait(kTimeout).state, DocumentRecomputeState::Completed);
    featureA->touch();
    featureB->touch();

    struct PauseGate
    {
        std::mutex mutex;
        std::condition_variable changed;
        bool entered {false};
        bool release {false};
        bool timedOut {false};
    };
    auto pauseGate = std::make_shared<PauseGate>();

    std::atomic<int> aDeletedCalls {0};
    std::atomic<int> aStableCalls {0};
    std::atomic<int> bStableCalls {0};
    std::thread::id aDeletedThread {};
    std::thread::id aStableThread {};
    std::thread::id bStableThread {};
    std::atomic<bool> queuedPendingOnRecomputedObject {false};

    ::fastsignals::scoped_connection aRecomputedObjectConn =
        docA->signalRecomputedObject.connect([&](const DocumentObject& object) {
            if (&object != featureA
                || queuedPendingOnRecomputedObject.exchange(true, std::memory_order_acq_rel)) {
                return;
            }
            pendingA->setStatus(ObjectStatus::PendingRecompute, true);
            docA->removeObject(pendingA);
            pendingA->setStatus(ObjectStatus::PendingRecompute, false);
        });
    ::fastsignals::scoped_connection aRecomputedConn = docA->signalRecomputed.connect(
        [pauseGate](const Document&, const std::vector<DocumentObject*>&) {
            std::unique_lock<std::mutex> lock(pauseGate->mutex);
            pauseGate->entered = true;
            pauseGate->changed.notify_all();
            if (!pauseGate->changed.wait_for(lock, kTimeout, [&] { return pauseGate->release; })) {
                pauseGate->timedOut = true;
            }
        });
    ::fastsignals::scoped_connection aDeletedConn =
        docA->signalDeletedObject.connect([&](const DocumentObject&) {
            aDeletedThread = std::this_thread::get_id();
            aDeletedCalls.fetch_add(1, std::memory_order_release);
        });
    ::fastsignals::scoped_connection aStableConn =
        docA->signalBecameStable.connect([&](const Document&) {
            aStableThread = std::this_thread::get_id();
            aStableCalls.fetch_add(1, std::memory_order_release);
        });
    ::fastsignals::scoped_connection bStableConn =
        docB->signalBecameStable.connect([&](const Document&) {
            bStableThread = std::this_thread::get_id();
            bStableCalls.fetch_add(1, std::memory_order_release);
        });

    std::string errorA;
    bool pendingRemovedAtReturn = false;
    bool readyAtReturn = false;
    int stableAtReturn = 0;
    std::thread threadA([&] {
        try {
            docA->recompute();
            pendingRemovedAtReturn = (docA->getObject("PendingA") == nullptr);
            readyAtReturn = docA->getMutationReadiness().ready;
            stableAtReturn = aStableCalls.load(std::memory_order_acquire);
        }
        catch (const std::exception& error) {
            errorA = error.what();
        }
        catch (...) {
            errorA = "unknown exception";
        }
    });
    struct ReleaseAndJoinA
    {
        std::shared_ptr<PauseGate> gate;
        std::thread& worker;
        ~ReleaseAndJoinA()
        {
            {
                std::lock_guard<std::mutex> lock(gate->mutex);
                gate->release = true;
            }
            gate->changed.notify_all();
            if (worker.joinable()) {
                worker.join();
            }
        }
    } releaseGuardA {pauseGate, threadA};

    {
        std::unique_lock<std::mutex> lock(pauseGate->mutex);
        ASSERT_TRUE(
            pauseGate->changed.wait_for(lock, kTimeout, [&] { return pauseGate->entered; }));
    }

    ASSERT_TRUE(queuedPendingOnRecomputedObject.load(std::memory_order_acquire));
    ASSERT_FALSE(docA->recomputeCoordinator().hasPendingWork());
    ASSERT_TRUE(docA->getMutationReadiness().pendingRemoval);
    ASSERT_TRUE(docA->executionLane()->isIdle());
    ASSERT_TRUE(docA->executionLane()->hasActiveOwnerWork());

    // Run docB's recompute teardown completely while docA is paused inside
    // signalRecomputed (with dispatchToOwner active and pending removals queued).
    struct PeerDoneState
    {
        std::mutex mutex;
        std::condition_variable changed;
        bool done {false};
        std::string error;
    };
    auto peerDone = std::make_shared<PeerDoneState>();
    std::thread threadB([docB, peerDone] {
        std::string err;
        try {
            docB->recompute();
        }
        catch (const std::exception& error) {
            err = error.what();
        }
        catch (...) {
            err = "unknown exception";
        }
        {
            std::lock_guard<std::mutex> lock(peerDone->mutex);
            peerDone->error = std::move(err);
            peerDone->done = true;
        }
        peerDone->changed.notify_all();
    });
    struct JoinB
    {
        std::thread& worker;
        ~JoinB()
        {
            if (worker.joinable()) {
                worker.join();
            }
        }
    } joinGuardB {threadB};

    bool docBCompletedWhileAPaused = false;
    {
        std::unique_lock<std::mutex> lock(peerDone->mutex);
        docBCompletedWhileAPaused = peerDone->changed.wait_for(
            lock, std::chrono::seconds(5), [&] { return peerDone->done; });
    }
    const bool docAPendingStillUntouched = (docA->getObject("PendingA") != nullptr);
    const bool docARecomputingWhilePaused = docA->getMutationReadiness().recomputing;

    {
        std::lock_guard<std::mutex> lock(pauseGate->mutex);
        pauseGate->release = true;
    }
    pauseGate->changed.notify_all();
    threadA.join();
    threadB.join();
    static_cast<void>(joinGuardB);
    static_cast<void>(releaseGuardA);

    EXPECT_TRUE(errorA.empty()) << errorA;
    EXPECT_TRUE(peerDone->error.empty()) << peerDone->error;
    EXPECT_FALSE(pauseGate->timedOut);
    EXPECT_TRUE(docBCompletedWhileAPaused)
        << "docB teardown stalled waiting for docA while docA was paused in signalRecomputed";
    EXPECT_TRUE(docAPendingStillUntouched);
    EXPECT_FALSE(docARecomputingWhilePaused);
    EXPECT_TRUE(pendingRemovedAtReturn);
    EXPECT_TRUE(readyAtReturn);
    EXPECT_EQ(stableAtReturn, 1);
    EXPECT_EQ(aDeletedCalls.load(std::memory_order_acquire), 1);
    EXPECT_EQ(aStableCalls.load(std::memory_order_acquire), 1);
    EXPECT_EQ(bStableCalls.load(std::memory_order_acquire), 1);
    EXPECT_EQ(aDeletedThread, docA->executionLane()->ownerThreadId());
    EXPECT_EQ(aStableThread, docA->executionLane()->ownerThreadId());
    EXPECT_EQ(bStableThread, docB->executionLane()->ownerThreadId());
    EXPECT_TRUE(docA->getMutationReadiness().ready);
    EXPECT_TRUE(docB->getMutationReadiness().ready);
    EXPECT_FALSE(docA->executionLane()->hasActiveOwnerWork());
    EXPECT_FALSE(docB->executionLane()->hasActiveOwnerWork());

    static_cast<void>(aRecomputedObjectConn);
    static_cast<void>(aRecomputedConn);
    static_cast<void>(aDeletedConn);
    static_cast<void>(aStableConn);
    static_cast<void>(bStableConn);
}

TEST_F(RecomputeTeardownLifetimeTest,
       foreignTeardownDuringSignalRecomputedDoesNotDropBecameStable)
{
    auto* docA = createDocument("TeardownStableDropA");
    auto* docB = createDocument("TeardownStableDropB");
    auto* docC = createDocument("TeardownStableDropC");
    ASSERT_NE(docA, nullptr);
    ASSERT_NE(docB, nullptr);
    ASSERT_NE(docC, nullptr);
    ASSERT_NE(docA->executionLane(), nullptr);
    ASSERT_NE(docB->executionLane(), nullptr);
    ASSERT_NE(docC->executionLane(), nullptr);

    auto* featureA = docA->addObject<FeatureTest>("FeatureA");
    auto* pendingB = docB->addObject<FeatureTest>("PendingB");
    auto* pendingC = docC->addObject<FeatureTest>("PendingC");
    ASSERT_NE(featureA, nullptr);
    ASSERT_NE(pendingB, nullptr);
    ASSERT_NE(pendingC, nullptr);
    ASSERT_EQ(docA->recomputeAsync()->wait(kTimeout).state, DocumentRecomputeState::Completed);
    ASSERT_EQ(docB->recomputeAsync()->wait(kTimeout).state, DocumentRecomputeState::Completed);
    ASSERT_EQ(docC->recomputeAsync()->wait(kTimeout).state, DocumentRecomputeState::Completed);
    featureA->touch();
    pendingB->setStatus(ObjectStatus::PendingRecompute, true);
    docB->removeObject(pendingB);
    pendingB->setStatus(ObjectStatus::PendingRecompute, false);
    pendingC->setStatus(ObjectStatus::PendingRecompute, true);
    docC->removeObject(pendingC);
    pendingC->setStatus(ObjectStatus::PendingRecompute, false);

    struct PauseGate
    {
        std::mutex mutex;
        std::condition_variable changed;
        bool entered {false};
        bool release {false};
        bool timedOut {false};
    };
    auto pauseA = std::make_shared<PauseGate>();
    auto pauseC = std::make_shared<PauseGate>();

    std::atomic<int> aStableCalls {0};
    std::atomic<int> bStableCalls {0};
    std::atomic<int> cStableCalls {0};

    ::fastsignals::scoped_connection aRecomputedConn = docA->signalRecomputed.connect(
        [pauseA](const Document&, const std::vector<DocumentObject*>&) {
            std::unique_lock<std::mutex> lock(pauseA->mutex);
            pauseA->entered = true;
            pauseA->changed.notify_all();
            if (!pauseA->changed.wait_for(lock, kTimeout, [&] { return pauseA->release; })) {
                pauseA->timedOut = true;
            }
        });
    ::fastsignals::scoped_connection cDeletedConn =
        docC->signalDeletedObject.connect([pauseC](const DocumentObject&) {
            std::unique_lock<std::mutex> lock(pauseC->mutex);
            pauseC->entered = true;
            pauseC->changed.notify_all();
            if (!pauseC->changed.wait_for(lock, kTimeout, [&] { return pauseC->release; })) {
                pauseC->timedOut = true;
            }
        });
    ::fastsignals::scoped_connection aStableConn = docA->signalBecameStable.connect(
        [&](const Document&) { aStableCalls.fetch_add(1, std::memory_order_release); });
    ::fastsignals::scoped_connection bStableConn = docB->signalBecameStable.connect(
        [&](const Document&) { bStableCalls.fetch_add(1, std::memory_order_release); });
    ::fastsignals::scoped_connection cStableConn = docC->signalBecameStable.connect(
        [&](const Document&) { cStableCalls.fetch_add(1, std::memory_order_release); });

    std::string errorA;
    std::thread threadA([&] {
        try {
            docA->recompute();
        }
        catch (const std::exception& error) {
            errorA = error.what();
        }
    });
    struct ReleaseGuard
    {
        std::shared_ptr<PauseGate> gateA;
        std::shared_ptr<PauseGate> gateC;
        std::thread& workerA;
        ~ReleaseGuard()
        {
            {
                std::lock_guard<std::mutex> lock(gateA->mutex);
                gateA->release = true;
            }
            gateA->changed.notify_all();
            {
                std::lock_guard<std::mutex> lock(gateC->mutex);
                gateC->release = true;
            }
            gateC->changed.notify_all();
            if (workerA.joinable()) {
                workerA.join();
            }
        }
    } guard {pauseA, pauseC, threadA};

    {
        std::unique_lock<std::mutex> lock(pauseA->mutex);
        ASSERT_TRUE(pauseA->changed.wait_for(lock, kTimeout, [&] { return pauseA->entered; }));
    }
    ASSERT_FALSE(docA->recomputeCoordinator().hasPendingWork());
    ASSERT_TRUE(docA->executionLane()->isIdle());
    ASSERT_TRUE(docA->executionLane()->hasActiveOwnerWork());

    // Start docB's recompute teardown while docA is paused in signalRecomputed,
    // and hold docB inside its foreign-drain phase (after docB's foreign
    // admission loop has inspected docA and admitted docC) while docA resumes.
    auto commandB = submitLaneRecompute(*docB, "peer-teardown-holds-depth");
    CommandDrain drainB {commandB};
    {
        std::unique_lock<std::mutex> lock(pauseC->mutex);
        ASSERT_TRUE(pauseC->changed.wait_for(lock, kTimeout, [&] { return pauseC->entered; }));
    }
    EXPECT_FALSE(docA->getMutationReadiness().recomputing);

    {
        std::lock_guard<std::mutex> lock(pauseA->mutex);
        pauseA->release = true;
    }
    pauseA->changed.notify_all();
    threadA.join();

    const int stableCallsAfterAReturned = aStableCalls.load(std::memory_order_acquire);
    const bool docAReadyAfterReturn = docA->getMutationReadiness().ready;

    {
        std::lock_guard<std::mutex> lock(pauseC->mutex);
        pauseC->release = true;
    }
    pauseC->changed.notify_all();
    const auto snapshotB = waitForLaneCommand(commandB);
    static_cast<void>(drainB);
    static_cast<void>(guard);

    EXPECT_TRUE(errorA.empty()) << errorA;
    EXPECT_FALSE(pauseA->timedOut);
    EXPECT_FALSE(pauseC->timedOut);
    EXPECT_EQ(snapshotB.state, DocumentCommandState::Completed) << snapshotB.diagnostic;
    EXPECT_EQ(stableCallsAfterAReturned, 1);
    EXPECT_TRUE(docAReadyAfterReturn);
    EXPECT_EQ(aStableCalls.load(std::memory_order_acquire), 1);
    EXPECT_EQ(bStableCalls.load(std::memory_order_acquire), 1);
    EXPECT_EQ(cStableCalls.load(std::memory_order_acquire), 1);
    EXPECT_EQ(docB->getObject("PendingB"), nullptr);
    EXPECT_EQ(docC->getObject("PendingC"), nullptr);
    EXPECT_TRUE(docB->getMutationReadiness().ready);
    EXPECT_TRUE(docC->getMutationReadiness().ready);

    static_cast<void>(aRecomputedConn);
    static_cast<void>(cDeletedConn);
    static_cast<void>(aStableConn);
    static_cast<void>(bStableConn);
    static_cast<void>(cStableConn);
}

TEST_F(
    RecomputeTeardownLifetimeTest,
    unrelatedIdleDocumentIsUnblockedDuringOwnTeardownAndProtectedDuringForeignDrain
)
{
    auto* docA = createDocument("TeardownUnrelatedA");
    auto* docForeignPending = createDocument("TeardownUnrelatedForeignPending");
    auto* docIdle = createDocument("TeardownUnrelatedIdle");
    auto* docClosableOwn = createDocument("TeardownClosableOwn");
    auto* docClosableOrdinary = createDocument("TeardownClosableOrdinary");
    auto* docClosableForeign = createDocument("TeardownClosableForeign");
    ASSERT_NE(docA, nullptr);
    ASSERT_NE(docForeignPending, nullptr);
    ASSERT_NE(docIdle, nullptr);
    ASSERT_NE(docClosableOwn, nullptr);
    ASSERT_NE(docClosableOrdinary, nullptr);
    ASSERT_NE(docClosableForeign, nullptr);

    const std::string closableOwnName = docClosableOwn->getName();
    const std::string closableOrdinaryName = docClosableOrdinary->getName();
    const std::string closableForeignName = docClosableForeign->getName();

    auto* pendingA = docA->addObject<FeatureTest>("PendingA");
    auto* pendingForeign = docForeignPending->addObject<FeatureTest>("PendingForeign");
    auto* featureIdle = docIdle->addObject<FeatureTest>("FeatureIdle");
    ASSERT_NE(pendingA, nullptr);
    ASSERT_NE(pendingForeign, nullptr);
    ASSERT_NE(featureIdle, nullptr);
    ASSERT_EQ(docIdle->recomputeAsync()->wait(kTimeout).state, DocumentRecomputeState::Completed);
    const long initialExecCount = featureIdle->ExecCount.getValue();
    featureIdle->touch();

    pendingA->setStatus(ObjectStatus::PendingRecompute, true);
    docA->removeObject(pendingA);
    pendingA->setStatus(ObjectStatus::PendingRecompute, false);

    struct PauseGate
    {
        std::mutex mutex;
        std::condition_variable changed;
        bool entered {false};
        bool release {false};
        bool timedOut {false};
    };
    auto ownDrainGate = std::make_shared<PauseGate>();
    auto foreignDrainGate = std::make_shared<PauseGate>();

    std::atomic<int> idleStableCalls {0};
    std::atomic<int> aStableCalls {0};
    std::atomic<int> foreignPendingStableCalls {0};
    std::atomic<bool> closableForeignUnblockedDuringIdleStable {false};
    std::atomic<bool> closableForeignReadyDuringStable {false};
    std::atomic<bool> closableForeignCloseRejectedDuringStable {false};

    ::fastsignals::scoped_connection aDeletedConn =
        docA->signalDeletedObject.connect([ownDrainGate](const DocumentObject&) {
            std::unique_lock<std::mutex> lock(ownDrainGate->mutex);
            ownDrainGate->entered = true;
            ownDrainGate->changed.notify_all();
            if (!ownDrainGate->changed.wait_for(
                    lock, kTimeout, [&] { return ownDrainGate->release; })) {
                ownDrainGate->timedOut = true;
            }
        });
    ::fastsignals::scoped_connection foreignDeletedConn =
        docForeignPending->signalDeletedObject.connect([foreignDrainGate](const DocumentObject&) {
            std::unique_lock<std::mutex> lock(foreignDrainGate->mutex);
            foreignDrainGate->entered = true;
            foreignDrainGate->changed.notify_all();
            if (!foreignDrainGate->changed.wait_for(
                    lock, kTimeout, [&] { return foreignDrainGate->release; })) {
                foreignDrainGate->timedOut = true;
            }
        });
    ::fastsignals::scoped_connection idleStableConn = docIdle->signalBecameStable.connect(
        [&](const Document&) {
            if (idleStableCalls.fetch_add(1, std::memory_order_acq_rel) == 0) {
                closableForeignUnblockedDuringIdleStable.store(
                    GetApplication().closeDocument(closableOrdinaryName.c_str()),
                    std::memory_order_release
                );
            }
        }
    );
    ::fastsignals::scoped_connection aStableConn = docA->signalBecameStable.connect(
        [&](const Document&) { aStableCalls.fetch_add(1, std::memory_order_release); });
    ::fastsignals::scoped_connection foreignStableConn
        = docForeignPending->signalBecameStable.connect([&](const Document&) {
              closableForeignReadyDuringStable.store(
                  docClosableForeign->getMutationReadiness().ready,
                  std::memory_order_release
              );
              closableForeignCloseRejectedDuringStable.store(
                  !GetApplication().closeDocument(closableForeignName.c_str()),
                  std::memory_order_release
              );
              foreignPendingStableCalls.fetch_add(1, std::memory_order_release);
          });

    auto commandA = submitLaneRecompute(*docA, "unrelated-idle-not-blocked");
    CommandDrain drainA {commandA};
    struct ReleaseGates
    {
        std::shared_ptr<PauseGate> own;
        std::shared_ptr<PauseGate> foreign;
        ~ReleaseGates()
        {
            {
                std::lock_guard<std::mutex> lock(own->mutex);
                own->release = true;
            }
            own->changed.notify_all();
            {
                std::lock_guard<std::mutex> lock(foreign->mutex);
                foreign->release = true;
            }
            foreign->changed.notify_all();
        }
    } releaseGates {ownDrainGate, foreignDrainGate};

    // Phase 1: docA is draining its own pending removal (before foreign
    // admission). Unrelated idle documents must remain completely unblocked.
    {
        std::unique_lock<std::mutex> lock(ownDrainGate->mutex);
        ASSERT_TRUE(
            ownDrainGate->changed.wait_for(lock, kTimeout, [&] { return ownDrainGate->entered; }));
    }
    EXPECT_FALSE(docIdle->getMutationReadiness().recomputing);
    EXPECT_EQ(docIdle->recompute(), 1);
    EXPECT_EQ(featureIdle->ExecCount.getValue(), initialExecCount + 1);
    EXPECT_FALSE(featureIdle->isTouched());
    EXPECT_EQ(idleStableCalls.load(std::memory_order_acquire), 1);
    EXPECT_TRUE(closableForeignUnblockedDuringIdleStable.load(std::memory_order_acquire));
    EXPECT_TRUE(docIdle->getMutationReadiness().ready);
    EXPECT_NO_THROW(
        static_cast<void>(docIdle->collaborationService().captureSemanticRevisions({})));
    EXPECT_TRUE(GetApplication().closeDocument(closableOwnName.c_str()));

    // Re-dirty docIdle and queue docForeignPending's pending removal before docA
    // proceeds to foreign pending-removal admission/drain (keeping Phase 1's
    // docIdle->recompute() from draining docForeignPending prematurely).
    docIdle->executionLane()->dispatchToOwner([featureIdle] { featureIdle->touch(); });
    pendingForeign->setStatus(ObjectStatus::PendingRecompute, true);
    docForeignPending->removeObject(pendingForeign);
    pendingForeign->setStatus(ObjectStatus::PendingRecompute, false);
    {
        std::lock_guard<std::mutex> lock(ownDrainGate->mutex);
        ownDrainGate->release = true;
    }
    ownDrainGate->changed.notify_all();

    // Phase 2: docA is draining docForeignPending's pending removal. Because
    // this is a cross-document foreign pending-removal pass, idle live peer
    // documents in the snapshot remain safely pinned and protected across both
    // foreign deletion and BecameStable notifications, then resume normal work
    // once teardown completes.
    {
        std::unique_lock<std::mutex> lock(foreignDrainGate->mutex);
        ASSERT_TRUE(foreignDrainGate->changed.wait_for(
            lock, kTimeout, [&] { return foreignDrainGate->entered; }));
    }
    EXPECT_TRUE(docIdle->getMutationReadiness().recomputing);
    EXPECT_FALSE(docIdle->getMutationReadiness().ready);
    EXPECT_TRUE(docClosableForeign->getMutationReadiness().recomputing);
    EXPECT_FALSE(docClosableForeign->getMutationReadiness().ready);
    EXPECT_FALSE(GetApplication().closeDocument(closableForeignName.c_str()));

    {
        std::lock_guard<std::mutex> lock(foreignDrainGate->mutex);
        foreignDrainGate->release = true;
    }
    foreignDrainGate->changed.notify_all();

    const auto snapshotA = waitForLaneCommand(commandA);
    static_cast<void>(drainA);
    static_cast<void>(releaseGates);

    EXPECT_FALSE(ownDrainGate->timedOut);
    EXPECT_FALSE(foreignDrainGate->timedOut);
    EXPECT_EQ(snapshotA.state, DocumentCommandState::Completed) << snapshotA.diagnostic;
    EXPECT_EQ(docA->getObject("PendingA"), nullptr);
    EXPECT_EQ(docForeignPending->getObject("PendingForeign"), nullptr);
    EXPECT_TRUE(docA->getMutationReadiness().ready);
    EXPECT_TRUE(docForeignPending->getMutationReadiness().ready);
    EXPECT_EQ(aStableCalls.load(std::memory_order_acquire), 1);
    EXPECT_EQ(foreignPendingStableCalls.load(std::memory_order_acquire), 1);
    EXPECT_TRUE(closableForeignReadyDuringStable.load(std::memory_order_acquire));
    EXPECT_TRUE(closableForeignCloseRejectedDuringStable.load(std::memory_order_acquire));

    EXPECT_FALSE(docIdle->getMutationReadiness().recomputing);
    EXPECT_EQ(docIdle->recompute(), 1);
    EXPECT_EQ(featureIdle->ExecCount.getValue(), initialExecCount + 2);
    EXPECT_FALSE(featureIdle->isTouched());
    EXPECT_EQ(idleStableCalls.load(std::memory_order_acquire), 2);
    EXPECT_TRUE(docIdle->getMutationReadiness().ready);
    EXPECT_NO_THROW(static_cast<void>(docIdle->collaborationService().captureSemanticRevisions({})));
    EXPECT_TRUE(GetApplication().closeDocument(closableForeignName.c_str()));

    static_cast<void>(aDeletedConn);
    static_cast<void>(foreignDeletedConn);
    static_cast<void>(idleStableConn);
    static_cast<void>(aStableConn);
    static_cast<void>(foreignStableConn);
}

// SPDX-License-Identifier: LGPL-2.1-or-later

#include "RecomputeHandle.h"

#include "Document.h"
#include "DocumentCollaborationService.h"
#include "DocumentCommandHandle.h"
#include "DocumentExecutionLane.h"
#include "DocumentObserver.h"
#include "DocumentWouldBlock.h"
#include "MutationClassification.h"

#include <Base/Interpreter.h>

#include <QCoreApplication>
#include <QEventLoop>

#include <algorithm>
#include <future>
#include <thread>
#include <utility>

using namespace std::chrono_literals;

namespace App
{

const char* documentRecomputeStateName(const DocumentRecomputeState state) noexcept
{
    switch (state) {
        case DocumentRecomputeState::Running:
            return "running";
        case DocumentRecomputeState::Cancelling:
            return "cancelling";
        case DocumentRecomputeState::Completed:
            return "completed";
        case DocumentRecomputeState::PartialFailure:
            return "partial_failure";
        case DocumentRecomputeState::Cancelled:
            return "cancelled";
    }
    return "unknown";
}

const char* documentRecomputeFeatureStateName(
    const DocumentRecomputeFeatureState state) noexcept
{
    switch (state) {
        case DocumentRecomputeFeatureState::Waiting:
            return "waiting";
        case DocumentRecomputeFeatureState::Preparing:
            return "preparing";
        case DocumentRecomputeFeatureState::Committing:
            return "committing";
        case DocumentRecomputeFeatureState::Committed:
            return "committed";
        case DocumentRecomputeFeatureState::Stale:
            return "stale";
        case DocumentRecomputeFeatureState::Failed:
            return "failed";
        case DocumentRecomputeFeatureState::Blocked:
            return "blocked";
        case DocumentRecomputeFeatureState::Cancelling:
            return "cancelling";
        case DocumentRecomputeFeatureState::Cancelled:
            return "cancelled";
    }
    return "unknown";
}

RecomputeHandle::RecomputeHandle(Document& document, const DocumentRecomputeId id)
    : _document(std::make_unique<DocumentWeakPtrT>(&document))
    , _lifetimeGate(document.collaborationService().lifetimeGate())
    , _id(id)
{}

RecomputeHandle::RecomputeHandle(Document& document, RecomputeCommandHandle command)
    : RecomputeHandle(document, command.recomputeId())
{
    _command = std::make_unique<RecomputeCommandHandle>(std::move(command));
}

RecomputeHandle::~RecomputeHandle() = default;

DocumentRecomputeId RecomputeHandle::id() const noexcept
{
    return _id;
}

Document* RecomputeHandle::document() const noexcept
{
    return _document ? **_document : nullptr;
}

DocumentRecomputeSnapshot RecomputeHandle::closedDocumentSnapshot() const
{
    DocumentRecomputeSnapshot snapshot;
    snapshot.id = _id;
    snapshot.state = DocumentRecomputeState::Cancelled;
    snapshot.diagnostic = "recompute document is no longer live";
    return snapshot;
}

void RecomputeHandle::finalizeIfTerminal(
    Document& document,
    const DocumentRecomputeSnapshot& snapshot)
{
    if (snapshot.terminal()
        && document.recomputeCoordinator().claimPresentationFinalization(_id)) {
        document.finalizeDetachedRecompute(snapshot);
    }
}

DocumentRecomputeSnapshot RecomputeHandle::status()
{
    const DocumentCollaborationService::LifecyclePin pin(_lifetimeGate);
    auto* owner = pin.document();
    if (!owner) {
        return closedDocumentSnapshot();
    }

    std::optional<DocumentRecomputeSnapshot> snapshot;
    if (const auto* lane = owner->executionLane()) {
        snapshot = lane->recomputeStatus(_id);
    }
    else {
        snapshot = owner->recomputeCoordinator().status(_id);
    }
    if (!snapshot) {
        DocumentRecomputeSnapshot unavailable;
        unavailable.id = _id;
        unavailable.state = DocumentRecomputeState::Cancelled;
        unavailable.diagnostic = "recompute result is unavailable";
        return unavailable;
    }
    if (_command) {
        const auto command = _command->status();
        // An evicted command has a synthetic Failed status with no recompute
        // observation. It must not replace a retained coordinator result.
        if (command.recompute && command.recompute->id == _id) {
            if (!command.terminal() && snapshot->terminal()) {
                // Computation can finish before presentation callbacks and
                // lane retirement. done()/poll() must include that work.
                snapshot->state = command.state == DocumentCommandState::Cancelling
                    ? DocumentRecomputeState::Cancelling
                    : DocumentRecomputeState::Running;
            }
            else if (command.state == DocumentCommandState::Failed) {
                snapshot->state = DocumentRecomputeState::PartialFailure;
                snapshot->diagnostic = command.diagnostic;
            }
            else if (command.state == DocumentCommandState::Cancelled) {
                snapshot->state = DocumentRecomputeState::Cancelled;
                snapshot->diagnostic = command.diagnostic;
            }
        }
    }
    return *snapshot;
}

bool RecomputeHandle::poll()
{
    return status().terminal();
}

bool RecomputeHandle::cancel(std::string reason)
{
    if (_command) {
        return _command->cancel(std::move(reason));
    }
    const DocumentCollaborationService::LifecyclePin pin(_lifetimeGate);
    auto* owner = pin.document();
    if (!owner) {
        return false;
    }

    return owner->recomputeCoordinator().cancel(_id, std::move(reason));
}

DocumentRecomputeSnapshot RecomputeHandle::waitForCommand(
    const std::chrono::milliseconds timeout)
{
    if (timeout > 0ms && Internal::callerHasAmbientPropertySetter()) {
        throw DocumentWouldBlock(
            "recompute wait would block while a property setter is active");
    }
    const auto deadline = std::chrono::steady_clock::now() + std::max(timeout, 0ms);
    auto snapshot = status();
    if (snapshot.terminal() || timeout <= 0ms) {
        return snapshot;
    }
    {
        const DocumentCollaborationService::LifecyclePin pin(_lifetimeGate);
        if (auto* owner = pin.document(); owner && owner->isCollaborationOwnerThread()) {
            throw DocumentWouldBlock("RecomputeHandle::wait() cannot wait on its command owner");
        }
    }
    if (MainThreadSignalConfig::insideBlockingInvoke()) {
        throw DocumentWouldBlock("RecomputeHandle::wait() cannot wait inside a blocking callback");
    }
    // The lane drives this recompute. Dispatching a wait onto its owner would
    // prevent the owner from retiring the very command we are waiting for.
    std::optional<Base::PyGILStateRelease> release;
    if (Py_IsInitialized() && PyGILState_Check()) {
        release.emplace();
    }
    while (!snapshot.terminal() && std::chrono::steady_clock::now() < deadline) {
        if (DocumentWouldBlock::isGuiThread()) {
            MainThreadSignalConfig::serviceMarshalledTasks(2ms);
        }
        else {
            std::this_thread::sleep_for(2ms);
        }
        snapshot = status();
    }
    return snapshot;
}

DocumentRecomputeSnapshot RecomputeHandle::wait(const std::chrono::milliseconds timeout)
{
    if (_command) {
        return waitForCommand(timeout);
    }
    const auto boundedTimeout = std::max(timeout, 0ms);
    const auto deadline = std::chrono::steady_clock::now() + boundedTimeout;

    const DocumentCollaborationService::LifecyclePin pin(_lifetimeGate);
    auto* owner = pin.document();
    if (!owner) {
        return closedDocumentSnapshot();
    }
    // With an execution lane a GUI-thread wait hops to the owner and waits
    // without running the Qt event loop (DocumentExecutionLane::dispatchToOwner());
    // without one, waitOnOwner() would pump Qt on the GUI thread.
    auto* lane = owner->executionLane();
    // The lane pumps and finalizes an admitted command itself. Waiting from a
    // dispatch on its owner thread would prevent the command from finishing.
    if (lane && lane->waitForActiveRecompute(_id, deadline)) {
        return status();
    }
    if (!lane) {
        DocumentWouldBlock::throwIfGuiThread("RecomputeHandle::wait()", "RecomputeHandle::poll()");
    }

    auto idleDelay = 125us;
    const auto waitStepOnOwner = [&]() -> DocumentRecomputeSnapshot {
        // Register executing-thread admission on the lane owner thread so
        // synchronous callbacks during poll/finalization (e.g. headless
        // signalRecomputed -> closeDocument) are refused instead of deadlocking
        // on the caller's outer LifecyclePin.
        const DocumentCollaborationService::LifecyclePin ownerPin(_lifetimeGate);
        auto* pinnedOwner = ownerPin.document();
        if (!pinnedOwner) {
            return closedDocumentSnapshot();
        }
        // Pump one coordinator round on the owner thread only inside wait().
        const bool progressed = pinnedOwner->recomputeCoordinator().poll(_id);
        auto coordinatorSnapshot = pinnedOwner->recomputeCoordinator().status(_id);
        if (!coordinatorSnapshot) {
            return closedDocumentSnapshot();
        }
        finalizeIfTerminal(*pinnedOwner, *coordinatorSnapshot);
        const auto snapshot = status();
        if (snapshot.terminal() || std::chrono::steady_clock::now() >= deadline) {
            return snapshot;
        }
        if (QCoreApplication::instance()) {
            QCoreApplication::processEvents(QEventLoop::ExcludeUserInputEvents, 5);
        }
        // A commit can immediately make another feature ready. Only back off
        // when there was no progress, retaining the old limit for slow work.
        if (progressed) {
            idleDelay = 125us;
        }
        else {
            std::this_thread::sleep_for(idleDelay);
            idleDelay = std::min(idleDelay * 2, 2000us);
        }
        return snapshot;
    };
    const bool dispatchViaLane = lane && !owner->isCollaborationOwnerThread();
    DocumentRecomputeSnapshot snapshot;
    do {
        if (dispatchViaLane) {
            try {
                Internal::SetterOwnerDispatchScope setterOwnerDispatch(*owner);
                snapshot = lane->dispatchToOwner(waitStepOnOwner, true, true);
            }
            catch (const std::future_error&) {
                return closedDocumentSnapshot();
            }
            catch (const DocumentWouldBlock&) {
                if (lane->isClosingOrShuttingDown()
                    || !DocumentCollaborationService::LifecyclePin(_lifetimeGate)) {
                    return closedDocumentSnapshot();
                }
                throw;
            }
        }
        else {
            snapshot = waitStepOnOwner();
        }
    } while (!snapshot.terminal() && std::chrono::steady_clock::now() < deadline);
    return snapshot;
}

}  // namespace App

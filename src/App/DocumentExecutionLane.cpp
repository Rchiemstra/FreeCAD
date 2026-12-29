// SPDX-License-Identifier: LGPL-2.1-or-later

#include "DocumentExecutionLane.h"
#include "private/DocumentCommandReceipt.h"
#include "private/DocumentRecomputeObservation.h"

#include "Application.h"
#include "Document.h"
#include "private/PreparedLabelReferenceUpdates.h"

#include "DocumentCollaborationService.h"
#include "DocumentCrossDocumentSnapshot.h"
#include "DocumentExecutionTelemetry.h"
#include "DocumentObject.h"
#include "DocumentWouldBlock.h"
#include "Property.h"
#include "PropertyStandard.h"
#include "RecomputeHandle.h"

#include <Base/Console.h>
#include <Base/Exception.h>
#include <Base/Persistence.h>

#include <algorithm>
#include <chrono>
#include <deque>
#include <mutex>
#include <sstream>
#include <unordered_set>
#include <utility>

using namespace std::chrono_literals;

namespace App
{

namespace DocumentExecutionLaneDetail
{
thread_local bool g_guiDispatchPumpActive = false;
}  // namespace DocumentExecutionLaneDetail

bool documentExecutionLaneGuiDispatchPumpActive() noexcept
{
    return DocumentExecutionLaneDetail::g_guiDispatchPumpActive;
}

DocumentExecutionLaneGuiDispatchPumpScope::DocumentExecutionLaneGuiDispatchPumpScope()
{
    DocumentExecutionLaneDetail::g_guiDispatchPumpActive = true;
}

DocumentExecutionLaneGuiDispatchPumpScope::~DocumentExecutionLaneGuiDispatchPumpScope()
{
    DocumentExecutionLaneDetail::g_guiDispatchPumpActive = false;
}

// ---------------------------------------------------------------------------
// M4/M9: Process-level terminal-snapshot archive (LRU, ~64 per document instance)
// ---------------------------------------------------------------------------
namespace
{

static_assert(std::is_nothrow_move_constructible_v<DocumentCommandSnapshot>);

struct TerminalArchive
{
    static constexpr std::size_t kLruCap = 64;
    static constexpr std::size_t kClosedDocumentCap = 32;

    struct Entry
    {
        DocumentCommandId commandId {0};
        DocumentCommandSnapshot snapshot;
        std::shared_ptr<const DocumentSaveOutcome> save;
    };

    mutable std::mutex mutex;
    std::unordered_map<DocumentInstanceId, std::deque<Entry>> perInstance;
    std::deque<DocumentInstanceId> closedOrder;
#if defined(FREECAD_DOCUMENTFILEWRITER_TEST_API)
    std::atomic<bool> failNextBind {false};
#endif
    std::unordered_map<DocumentInstanceId,
        std::unordered_map<DocumentCommandId, std::weak_ptr<Internal::DocumentCommandReceipt>>> receipts;

    std::shared_ptr<Internal::DocumentCommandReceipt> bind(
        DocumentInstanceId instance, DocumentCommandId command,
        const std::shared_ptr<Internal::DocumentCommandReceipt>& receipt)
    {
        std::lock_guard lock(mutex);
        try {
            auto& bucket = receipts[instance];
#if defined(FREECAD_DOCUMENTFILEWRITER_TEST_API)
            if (failNextBind.exchange(false)) {
                throw std::bad_alloc();
            }
#endif
            auto& entry = bucket[command];
            if (auto existing = entry.lock()) {
                return existing;
            }
            entry = receipt;
            return receipt;
        }
        catch (...) {
            auto found = receipts.find(instance);
            if (found != receipts.end() && found->second.empty()) {
                receipts.erase(found);
            }
            throw;
        }
    }

    std::shared_ptr<Internal::DocumentCommandReceipt> add(
        DocumentInstanceId instanceId, DocumentCommandId commandId,
        DocumentCommandSnapshot& snapshot,
        std::shared_ptr<const DocumentSaveOutcome> save = {})
    {
        std::lock_guard lock(mutex);
        std::shared_ptr<Internal::DocumentCommandReceipt> receipt;
        auto instance = receipts.find(instanceId);
        if (instance != receipts.end()) {
            auto command = instance->second.find(commandId);
            if (command != instance->second.end()) {
                receipt = command->second.lock();
                instance->second.erase(command);
            }
            if (instance->second.empty()) {
                receipts.erase(instance);
            }
        }
        const DocumentCommandSnapshot* terminal = &snapshot;
        if (receipt) {
            std::lock_guard receiptLock(receipt->mutex);
            // Transfer the already-built observation: publication must not need
            // to allocate in order to preserve an accepted receipt.
            receipt->terminal.emplace(std::move(snapshot));
            receipt->save = save;
            terminal = &*receipt->terminal;
        }
        auto archive = [&] {
            auto& bucket = perInstance[instanceId];
            while (bucket.size() >= kLruCap) {
                bucket.pop_front();
            }
            bucket.push_back({commandId, *terminal, std::move(save)});
        };
        if (receipt) {
            try {
                archive();
            }
            catch (...) {
                // The owned receipt is authoritative; transient history is best effort.
            }
        }
        else {
            archive();
        }
        return receipt;
    }

    /** Remember a closed document and drop the oldest closed buckets past the cap. */
    void noteDocumentClosed(DocumentInstanceId instanceId)
    {
        std::lock_guard lock(mutex);
        closedOrder.erase(
            std::remove(closedOrder.begin(), closedOrder.end(), instanceId),
            closedOrder.end());
        closedOrder.push_back(instanceId);
        while (closedOrder.size() > kClosedDocumentCap) {
            const auto oldest = closedOrder.front();
            closedOrder.pop_front();
            perInstance.erase(oldest);
        }
    }

    std::optional<DocumentCommandSnapshot> find(DocumentInstanceId instanceId,
                                                 DocumentCommandId commandId) const
    {
        std::lock_guard lock(mutex);
        const auto it = perInstance.find(instanceId);
        if (it == perInstance.end()) {
            return std::nullopt;
        }
        for (const auto& entry : it->second) {
            if (entry.commandId == commandId) {
                return entry.snapshot;
            }
        }
        return std::nullopt;
    }

    std::shared_ptr<const DocumentSaveOutcome> findSave(DocumentInstanceId instanceId,
                                                         DocumentCommandId commandId) const
    {
        std::lock_guard lock(mutex);
        const auto it = perInstance.find(instanceId);
        if (it != perInstance.end()) {
            for (const auto& entry : it->second) {
                if (entry.commandId == commandId) {
                    return entry.save;
                }
            }
        }
        return nullptr;
    }
};

TerminalArchive& getTerminalArchive()
{
    static auto* instance = new TerminalArchive;
    return *instance;
}

}  // namespace

#if defined(FREECAD_DOCUMENTFILEWRITER_TEST_API)
void Internal::failNextReceiptBindingForTesting() noexcept
{
    getTerminalArchive().failNextBind = true;
}

std::size_t Internal::pendingReceiptsForTesting(DocumentInstanceId instance)
{
    auto& archive = getTerminalArchive();
    std::lock_guard lock(archive.mutex);
    const auto found = archive.receipts.find(instance);
    return found == archive.receipts.end() ? 0 : found->second.size();
}
#endif

std::optional<DocumentCommandSnapshot>
findTerminalCommandSnapshot(DocumentInstanceId instanceId,
                            DocumentCommandId commandId) noexcept
{
    try {
        return getTerminalArchive().find(instanceId, commandId);
    }
    catch (...) {
        return std::nullopt;
    }
}

std::shared_ptr<const DocumentSaveOutcome>
findCommandSaveOutcome(DocumentInstanceId instanceId, DocumentCommandId commandId)
{
    return getTerminalArchive().findSave(instanceId, commandId);
}

DocumentExecutionClosePolicy::UnresponsiveLaneAction
DocumentExecutionClosePolicy::recommendedActionWhileLaneBusy(const bool stalled) noexcept
{
    return stalled ? UnresponsiveLaneAction::RequestProcessExit
                   : UnresponsiveLaneAction::KeepWaiting;
}

std::chrono::milliseconds DocumentExecutionLane::guiSyncAdmissionTimeout() const noexcept
{
    constexpr long kDefaultMs = 500;
    try {
        const long ms = static_cast<long>(
            GetApplication()
                .GetParameterGroupByPath("User parameter:BaseApp/Preferences/Document")
                ->GetInt("GuiSyncAdmissionTimeoutMs", kDefaultMs));
        return std::chrono::milliseconds(ms < 0 ? 0 : ms);
    }
    catch (...) {
        return std::chrono::milliseconds(kDefaultMs);
    }
}

namespace
{

struct LaneRegistry
{
    std::mutex mutex;
    std::unordered_map<DocumentInstanceId, std::weak_ptr<DocumentExecutionLane>> lanes;
};

LaneRegistry& getLaneRegistry()
{
    static auto* registry = new LaneRegistry;
    return *registry;
}

void registerLane(const std::shared_ptr<DocumentExecutionLane>& lane)
{
    auto& registry = getLaneRegistry();
    std::lock_guard lock(registry.mutex);
    registry.lanes[lane->identity().documentInstanceId] = lane;
}

void unregisterLane(DocumentInstanceId instanceId)
{
    auto& registry = getLaneRegistry();
    std::lock_guard lock(registry.mutex);
    registry.lanes.erase(instanceId);
}

bool recomputeCommandsCoalesce(const DocumentCommand& left, const DocumentCommand& right)
{
    if (!left.recompute || !right.recompute) {
        return false;
    }
    const auto& first = *left.recompute;
    const auto& second = *right.recompute;
    // A key opts in to joining, but all execution inputs must still agree.
    return !first.coalescingKey.empty()
        && first.coalescingKey == second.coalescingKey
        && left.expectedRevisions == right.expectedRevisions
        && first.featureIds == second.featureIds
        && first.options == second.options
        && first.force == second.force
        && first.refreshRevisionFenceAfterEachCommit == second.refreshRevisionFenceAfterEachCommit
        && first.declaresCrossDocumentSnapshots == second.declaresCrossDocumentSnapshots;
}

enum class ExpectedRevisionFenceStatus
{
    Matched,
    Stale,
    Invalid
};

struct ExpectedRevisionFenceCheck
{
    ExpectedRevisionFenceStatus status;
    std::string diagnostic;
    std::vector<DocumentRevisionConflict> conflicts;
};

ExpectedRevisionFenceCheck checkExpectedRevisionFence(
    const Document& document,
    const std::vector<DocumentRevisionObservation>& expectedRevisions)
{
    if (expectedRevisions.empty()) {
        return {ExpectedRevisionFenceStatus::Matched, {}, {}};
    }
    std::unordered_set<DocumentRevisionKey, DocumentRevisionKeyHash> seen;
    seen.reserve(expectedRevisions.size());
    for (const auto& observation : expectedRevisions) {
        if (!observation.key.valid()) {
            return {ExpectedRevisionFenceStatus::Invalid,
                    "expected revision fence contains an invalid key",
                    {}};
        }
        if (!seen.insert(observation.key).second) {
            return {ExpectedRevisionFenceStatus::Invalid,
                    "expected revision fence contains duplicate keys",
                    {}};
        }
    }
    auto conflicts = document.collaborationRevisions().validate(expectedRevisions);
    if (conflicts.empty()) {
        return {ExpectedRevisionFenceStatus::Matched, {}, {}};
    }
    std::ostringstream diagnostic;
    diagnostic << "expected revision fence is stale";
    for (const auto& conflict : conflicts) {
        diagnostic << "; expected " << conflict.expected << " but current is "
                   << conflict.current;
    }
    return {ExpectedRevisionFenceStatus::Stale, diagnostic.str(), std::move(conflicts)};
}

bool commandRequiresBusyWhileActive(DocumentCommandKind kind) noexcept
{
    // Same predicate as owner-dispatch blocking (including active Recompute).
    return documentCommandKindBlocksOwnerDispatch(kind);
}

constexpr std::string_view laneTestBlockingCoalescingPrefix = "lane-stall:";

std::string commandExceptionDiagnostic(const Base::Exception& exception)
{
    return exception.what();
}

std::string commandExceptionDiagnostic(const std::exception& exception)
{
    return exception.what();
}

DocumentRecomputeId submitLaneTestBlockingRecompute(Document& document,
                                                      std::string_view token,
                                                      DocumentRecomputeId admissionId)
{
    DocumentRecomputeFeatureRequest feature;
    feature.featureId = "lane-stall-probe";
    feature.operationId = "document-execution-lane-stall-test";
    feature.intent.operationType = "FreeCAD.Tests.DocumentExecutionLaneBlockingRecompute";
    feature.intent.arguments = {{"token", std::string(token)}};
    feature.provenance = "DocumentExecutionLane responsiveness test";

    DocumentRecomputeRequest request;
    request.coalescingKey = std::string(laneTestBlockingCoalescingPrefix) + std::string(token);
    request.features.push_back(std::move(feature));
    return document.recomputeCoordinator().submit(std::move(request), admissionId);
}

DocumentCommandState mapRecomputeState(DocumentRecomputeState state)
{
    switch (state) {
        case DocumentRecomputeState::Running:
            return DocumentCommandState::Running;
        case DocumentRecomputeState::Cancelling:
            return DocumentCommandState::Cancelling;
        case DocumentRecomputeState::Completed:
            return DocumentCommandState::Completed;
        case DocumentRecomputeState::PartialFailure:
            return DocumentCommandState::Failed;
        case DocumentRecomputeState::Cancelled:
            return DocumentCommandState::Cancelled;
    }
    return DocumentCommandState::Failed;
}

}  // namespace

std::shared_ptr<DocumentExecutionLane> DocumentExecutionLane::create(
    Document& document,
    DocumentRevisionIdentityBinding identity)
{
    auto lane = std::shared_ptr<DocumentExecutionLane>(
        new DocumentExecutionLane(document, identity));
    lane->_handleState->lane = lane;
    registerLane(lane);
    lane->startOwnerThread();
    return lane;
}

std::shared_ptr<DocumentExecutionLane> DocumentExecutionLane::find(DocumentInstanceId instanceId)
{
    auto& registry = getLaneRegistry();
    std::lock_guard lock(registry.mutex);
    const auto found = registry.lanes.find(instanceId);
    if (found == registry.lanes.end()) {
        return nullptr;
    }
    return found->second.lock();
}

DocumentExecutionLane::DocumentExecutionLane(Document& document, DocumentRevisionIdentityBinding identity)
    : _document(document)
    , _lifetimeGate(document.collaborationService().lifetimeGate())
    , _identity(identity)
    , _handleState(std::make_shared<DocumentHandle::State>())
    , _telemetry(
          DocumentExecutionTelemetry::instance()
              .document(identity.documentInstanceId, identity.lifecycleEpoch)
      )
{
    _handleState->identity = identity;
}

void DocumentExecutionLane::startOwnerThread()
{
    // Pin `*this` before spawning so a fast GUI-thread closeDocument() cannot
    // reset DocumentP::executionLane and destroy `_workAvailable`/`_mutex`
    // while the owner thread is still running.
    _thread = std::thread([this, self = shared_from_this()] {
        _ownerThreadId = std::this_thread::get_id();
        _document.bindCollaborationOwnerThread(_ownerThreadId);
        {
            std::lock_guard lock(_mutex);
            _threadReady = true;
        }
        _workAvailable.notify_all();
        threadMain();
    });

    std::unique_lock lock(_mutex);
    _workAvailable.wait(lock, [this] { return _threadReady; });
}

DocumentExecutionLane::~DocumentExecutionLane()
{
    if (const auto hook = _destructorEntryTestHook.load(std::memory_order_acquire)) {
        try {
            hook(this);
        }
        catch (...) {
        }
    }
    {
        std::lock_guard lock(_mutex);
        _ownerDocumentAlive = false;
    }
    requestShutdown("document execution lane destroyed");
    joinThread();
    unregisterLane(_identity.documentInstanceId);
    getTerminalArchive().noteDocumentClosed(_identity.documentInstanceId);
    DocumentExecutionTelemetry::instance().removeDocument(_identity.documentInstanceId);
}

Document& DocumentExecutionLane::document() noexcept
{
    return _document;
}

const Document& DocumentExecutionLane::document() const noexcept
{
    return _document;
}

DocumentRevisionIdentityBinding DocumentExecutionLane::identity() const noexcept
{
    return _identity;
}

DocumentHandle DocumentExecutionLane::handle() const noexcept
{
    return DocumentHandle(_handleState);
}

std::thread::id DocumentExecutionLane::ownerThreadId() const noexcept
{
    return _ownerThreadId;
}

bool DocumentExecutionLane::isOwnerThread() const noexcept
{
    return std::this_thread::get_id() == _ownerThreadId;
}

void notifyDocumentExecutionLaneCloseAdmissionReleased(const Document& document) noexcept
{
    if (const auto* lane = document.executionLane()) {
        lane->notifyCloseAdmissionReleased();
    }
}

void notifyDocumentExecutionLaneCloseWaiters() noexcept
{
    std::vector<std::shared_ptr<DocumentExecutionLane>> lanes;
    {
        auto& registry = getLaneRegistry();
        std::lock_guard lock(registry.mutex);
        lanes.reserve(registry.lanes.size());
        for (const auto& entry : registry.lanes) {
            if (auto lane = entry.second.lock()) {
                lanes.push_back(std::move(lane));
            }
        }
    }
    for (const auto& lane : lanes) {
        if (const auto hook = Internal::closeWaiterNotifyTestHook.load(
                std::memory_order_acquire)) {
            try {
                hook(lane.get());
            }
            catch (...) {
            }
        }
        lane->notifyCloseAdmissionReleased();
    }
}

void DocumentExecutionLane::notifyCloseAdmissionReleased() const noexcept
{
    std::lock_guard lock(_mutex);
    ++_closeAdmissionGeneration;
    _workAvailable.notify_all();
}

std::uint64_t DocumentExecutionLane::closeAdmissionNotificationCount() const noexcept
{
    std::lock_guard lock(_mutex);
    return _closeAdmissionGeneration;
}

bool DocumentExecutionLane::waitForCloseRetry(std::uint64_t observedNotification) noexcept
{
    static_cast<void>(observedNotification);
    std::unique_lock lock(_mutex);
    while (!_active->cancelRequested.load(std::memory_order_acquire)) {
        const bool pending = _document.collaborationService().closeAdmissionActive()
            || _document.collaborationStableNotificationActive()
            || atomicPresentationMutationAdmissionActive();
        if (!pending) {
            return true;
        }
        const auto token = _closeAdmissionGeneration;
        if (const auto hook = _closeRetryWaitTestHook.load(std::memory_order_acquire)) {
            try {
                hook();
            }
            catch (...) {
            }
        }
        _workAvailable.wait(lock, [&] {
            return _closeAdmissionGeneration != token
                || _active->cancelRequested.load(std::memory_order_acquire);
        });
    }
    return false;
}

bool DocumentExecutionLane::isIdle() const noexcept
{
    if (_recoverySnapshotOwnerWorkInFlight.load(std::memory_order_acquire)) {
        return false;
    }
    std::lock_guard lock(_mutex);
    return !_active;
}

void DocumentExecutionLane::beginRecoverySnapshotOwnerWork() noexcept
{
    _recoverySnapshotOwnerWorkInFlight.store(true, std::memory_order_release);
}

void DocumentExecutionLane::endRecoverySnapshotOwnerWork() noexcept
{
    _recoverySnapshotOwnerWorkInFlight.store(false, std::memory_order_release);
    _workAvailable.notify_all();
}

bool DocumentExecutionLane::unpinnedOwnerDispatchBlocksForeignClose() const noexcept
{
    // Caller holds _mutex. Lock order is lane mutex, then the lifetime gate.
    if (_activeDispatchCount == 0 || isOwnerThread()
        || std::this_thread::get_id() == _marshalledCloseThread) {
        return false;
    }
    // GUI close stays refused for the whole dispatch. Headless close may
    // proceed while a pin is held: close waits for that pin, so the dispatch
    // unwinds before the document is deleted. With no pin left, closing would
    // destroy the document under the running dispatch.
    if (DocumentWouldBlock::isGuiThread()) {
        return true;
    }
    const auto gate = _lifetimeGate;
    if (!gate) {
        return true;
    }
    std::lock_guard gateLock(gate->mutex);
    return gate->activeAccesses == 0;
}

bool DocumentExecutionLane::permitsApplicationClose() const noexcept
{
    std::lock_guard lock(_mutex);
    if (_ownerDocumentAlive && _document.propertyMutationFrameActive()) {
        return false;
    }
    if (_active) {
        if (_active->command.kind == DocumentCommandKind::Close
            && (isOwnerThread() || std::this_thread::get_id() == _marshalledCloseThread)) {
            // Headless close runs inline on the owner thread. GUI close is
            // marshalled by the active Close command; admit only that caller.
            return true;
        }
        return false;
    }
    if (unpinnedOwnerDispatchBlocksForeignClose()) {
        return false;
    }
    if (_applicationClosing) {
        return false;
    }
    // Application::closeDocument publishes Closing and drains outstanding
    // collaboration admissions; do not reject here while they are still held.
    return true;
}

bool DocumentExecutionLane::tryBeginApplicationClose() noexcept
{
    std::lock_guard lock(_mutex);
    if (_ownerDocumentAlive && _document.propertyMutationFrameActive()) {
        return false;
    }
    if (_active) {
        if (_active->command.kind == DocumentCommandKind::Close
            && (isOwnerThread() || std::this_thread::get_id() == _marshalledCloseThread)) {
            return true;
        }
        return false;
    }
    if (unpinnedOwnerDispatchBlocksForeignClose()) {
        return false;
    }
    if (_applicationClosing) {
        return false;
    }
    _applicationClosing = true;
    return true;
}

void DocumentExecutionLane::cancelApplicationClose() noexcept
{
    {
        std::lock_guard lock(_mutex);
        _applicationClosing = false;
    }
    // Refused GUI close unseals the lifetime gate before cancelling. Observe
    // that here, still before the owner may drain a queued external touch.
    if (const auto hook = _beforeApplicationCloseWakeTestHook.load(std::memory_order_acquire)) {
        try {
            hook();
        }
        catch (...) {
        }
    }
    _workAvailable.notify_all();
}

void DocumentExecutionLane::commitApplicationClose() noexcept
{
    std::deque<std::function<void(const std::function<void()>&)>> dropped;
    decltype(_idleDispatchQueue) droppedIdle;
    {
        std::lock_guard lock(_mutex);
        _closeIrrevocable = true;
        _applicationClosing = true;
        dropped.swap(_dispatchQueue);
        droppedIdle.swap(_idleDispatchQueue);
    }
    // Destroy dropped tasks outside _mutex so their promises break and any
    // captured destructors (for example LifecyclePin or PyGILStateLocker) run
    // without holding lane::_mutex.
}

void DocumentExecutionLane::beginMarshalledCloseAdmission() noexcept
{
    std::lock_guard lock(_mutex);
    _marshalledCloseThread = std::this_thread::get_id();
}

void DocumentExecutionLane::endMarshalledCloseAdmission() noexcept
{
    std::lock_guard lock(_mutex);
    if (_marshalledCloseThread == std::this_thread::get_id()) {
        _marshalledCloseThread = {};
    }
}

bool DocumentExecutionLane::shutdownRequested() const noexcept
{
    std::lock_guard lock(_mutex);
    return _shutdownRequested;
}

bool DocumentExecutionLane::isClosingOrShuttingDown() const noexcept
{
    std::lock_guard lock(_mutex);
    return ownerDispatchRejectedLocked();
}

bool DocumentExecutionLane::isWatchdogStalled() const noexcept
{
    if (!_telemetry) {
        return false;
    }
    return _telemetry->snapshot().watchdog.stalled();
}

DocumentCommandSubmitOutcome DocumentExecutionLane::trySubmit(DocumentCommand command)
{
    return trySubmitRetained(std::move(command), nullptr);
}

DocumentCommandSubmitOutcome DocumentExecutionLane::trySubmitRetained(
    DocumentCommand command, std::shared_ptr<Internal::DocumentCommandReceipt>* receipt)
{
    DocumentCommandSubmitOutcome outcome;
    outcome.result = DocumentCommandSubmitResult::Closed;
    outcome.diagnostic = "document execution lane is closed";

    if (command.document != _identity) {
        outcome.result = DocumentCommandSubmitResult::Conflict;
        outcome.diagnostic = "command document identity does not match lane";
        return outcome;
    }

    std::lock_guard lock(_mutex);
    if (_shutdownRequested || !_ownerDocumentAlive || _applicationClosing) {
        outcome.result = DocumentCommandSubmitResult::Closed;
        outcome.diagnostic = _shutdownReason.empty() ? "document execution lane is closed"
                                                     : _shutdownReason;
        return outcome;
    }

    if (command.kind == DocumentCommandKind::Close && _document.propertyMutationFrameActive()) {
        recordBusyRejection(command.kind);
        outcome.result = DocumentCommandSubmitResult::Busy;
        outcome.diagnostic =
            "document execution lane is busy: a property mutation or notification is active";
        return outcome;
    }

    const auto rejectBusyCommandKinds = [&](DocumentCommandKind kind) -> bool {
        if (kind == DocumentCommandKind::Recompute || commandRequiresBusyWhileActive(kind)) {
            recordBusyRejection(kind);
            outcome.result = DocumentCommandSubmitResult::Busy;
            outcome.diagnostic = "document execution lane is busy";
            return true;
        }
        return false;
    };

    if (_recoverySnapshotOwnerWorkInFlight.load(std::memory_order_acquire)) {
        if (rejectBusyCommandKinds(command.kind)) {
            return outcome;
        }
    }

    // Bind named targets before coalescing so a new request cannot join a
    // command whose target was removed or replaced after its admission.
    if (command.kind == DocumentCommandKind::Recompute && command.recompute) {
        std::vector<DocumentRevisionKey> targetKeys;
        targetKeys.reserve(command.recompute->featureIds.size());
        for (const auto& featureId : command.recompute->featureIds) {
            targetKeys.push_back(DocumentRevisionKey::objectExistence(featureId));
        }
        try {
            auto observations = _document.collaborationRevisions().capture(targetKeys);
            for (auto& observation : observations) {
                const auto alreadySupplied = std::ranges::any_of(
                    command.expectedRevisions, [&](const auto& expected) {
                        return expected.key == observation.key;
                    });
                if (!alreadySupplied) {
                    command.expectedRevisions.push_back(std::move(observation));
                }
            }
        }
        catch (const std::invalid_argument& exception) {
            outcome.result = DocumentCommandSubmitResult::Unsupported;
            outcome.diagnostic = exception.what();
            return outcome;
        }
    }

    if (_active) {
        if (command.kind == DocumentCommandKind::Recompute
            && _active->command.kind == DocumentCommandKind::Recompute
            && recomputeCommandsCoalesce(command, _active->command)) {
            const auto fence = checkExpectedRevisionFence(_document, command.expectedRevisions);
            if (fence.status != ExpectedRevisionFenceStatus::Matched) {
                outcome.result = fence.status == ExpectedRevisionFenceStatus::Invalid
                    ? DocumentCommandSubmitResult::Unsupported
                    : DocumentCommandSubmitResult::Conflict;
                outcome.diagnostic = fence.diagnostic;
                outcome.conflicts = fence.conflicts;
                return outcome;
            }
            if (receipt) {
                *receipt = getTerminalArchive().bind(
                    _identity.documentInstanceId, _active->id, *receipt);
                std::lock_guard receiptLock((*receipt)->mutex);
                (*receipt)->recomputeId = *_active->recomputeId;
            }
            outcome.result = DocumentCommandSubmitResult::Accepted;
            outcome.commandId = _active->id;
            outcome.diagnostic = "joined active identical recompute";
            return outcome;
        }

        if (rejectBusyCommandKinds(command.kind)) {
            return outcome;
        }
    }

    const auto fence = checkExpectedRevisionFence(_document, command.expectedRevisions);
    if (fence.status == ExpectedRevisionFenceStatus::Invalid) {
        outcome.result = DocumentCommandSubmitResult::Unsupported;
        outcome.diagnostic = fence.diagnostic;
        return outcome;
    }
    if (fence.status == ExpectedRevisionFenceStatus::Stale) {
        outcome.result = DocumentCommandSubmitResult::Conflict;
        outcome.diagnostic = fence.diagnostic;
        outcome.conflicts = fence.conflicts;
        return outcome;
    }

    switch (command.kind) {
        case DocumentCommandKind::Recompute:
            if (!command.recompute) {
                outcome.result = DocumentCommandSubmitResult::Unsupported;
                outcome.diagnostic = "recompute command is missing payload";
                return outcome;
            }
            break;
        case DocumentCommandKind::Edit:
            if (!command.edit) {
                outcome.result = DocumentCommandSubmitResult::Unsupported;
                outcome.diagnostic = "edit command is missing payload";
                return outcome;
            }
            break;
        case DocumentCommandKind::Undo:
        case DocumentCommandKind::Redo:
        case DocumentCommandKind::Save:
        case DocumentCommandKind::Close:
            break;
        default:
            outcome.result = DocumentCommandSubmitResult::Unsupported;
            outcome.diagnostic = "unsupported document command kind";
            return outcome;
    }

    ActiveCommand active;
    active.id = _nextCommandId++;
    active.command = std::move(command);
    active.snapshot.id = active.id;
    active.snapshot.kind = active.command.kind;
    active.snapshot.document = _identity;
    active.snapshot.state = DocumentCommandState::Running;
    active.snapshot.progress = 0.0;
    active.snapshot.diagnostic = "accepted";
    active.lastProgressEpochMilliseconds = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());

    _active = std::move(active);
    if (_active->command.kind == DocumentCommandKind::Recompute) {
        DocumentRecomputeId admissionId {0};
        try {
            admissionId = _document.recomputeCoordinator().reserveAdmissionId();
        }
        catch (const std::exception& exception) {
            _active.reset();
            outcome.result = DocumentCommandSubmitResult::Unsupported;
            outcome.diagnostic = exception.what();
            return outcome;
        }
        _active->snapshot.recompute.emplace();
        _active->snapshot.recompute->id =
            static_cast<DocumentCommandRecomputeId>(admissionId);
        _active->snapshot.recompute->state = DocumentCommandRecomputeState::Running;
        _active->snapshot.recompute->diagnostic =
            "admitted; awaiting owner-thread coordinator submit";
        // M3: set recomputeId under the mutex so recomputeStatus can find it immediately.
        _active->recomputeId = static_cast<DocumentRecomputeId>(admissionId);
    }
    publishActiveSnapshotLocked(_active->snapshot);
    if (_telemetry) {
        _telemetry->beginWatchdog(documentCommandKindName(_active->command.kind));
    }
    try {
        if (receipt) {
            *receipt = getTerminalArchive().bind(
                _identity.documentInstanceId, _active->id, *receipt);
            if (_active->recomputeId) {
                std::lock_guard receiptLock((*receipt)->mutex);
                (*receipt)->recomputeId = *_active->recomputeId;
            }
        }
    }
    catch (...) {
        if (_telemetry) {
            _telemetry->endWatchdog();
            _telemetry->clearProgress();
        }
        _active.reset();
        throw;
    }

    outcome.result = DocumentCommandSubmitResult::Accepted;
    outcome.commandId = _active->id;
    _workAvailable.notify_one();
    return outcome;
}

DocumentCommandSnapshot DocumentExecutionLane::commandStatus(DocumentCommandId id) const
{
    std::lock_guard lock(_mutex);
    if (_active && _active->id == id) {
        auto snapshot = _active->snapshot;
        // Reflect watchdog stall on observation even when the owner is blocked
        // inside feature execute and has not yet pumped updateWatchdogState.
        if (snapshot.state == DocumentCommandState::Running && _telemetry
            && _telemetry->snapshot().watchdog.stalled()) {
            snapshot.state = DocumentCommandState::Stalled;
            const auto diagnostic = _telemetry->snapshot().watchdog.diagnostic;
            snapshot.diagnostic = diagnostic.empty()
                ? "document execution stalled without progress"
                : diagnostic;
        }
        return snapshot;
    }
    const auto found = _terminalSnapshots.find(id);
    if (found != _terminalSnapshots.end()) {
        return found->second;
    }

    DocumentCommandSnapshot unavailable;
    unavailable.id = id;
    unavailable.document = _identity;
    unavailable.state = DocumentCommandState::Failed;
    unavailable.diagnostic = "command is not known to the execution lane";
    return unavailable;
}

bool DocumentExecutionLane::activeRecomputeMatchesLocked(DocumentRecomputeId id) const
{
    return _active && _active->snapshot.recompute
        && (_active->recomputeId == id || _active->snapshot.recompute->id == id);
}

bool DocumentExecutionLane::waitForActiveRecompute(
    DocumentRecomputeId id,
    std::chrono::steady_clock::time_point deadline
) const
{
    std::optional<Base::PyGILStateRelease> release;
    std::unique_lock lock(_mutex);
    if (!activeRecomputeMatchesLocked(id)) {
        return false;
    }
    if (isOwnerThread() || std::chrono::steady_clock::now() >= deadline) {
        return true;
    }

    const bool onGui = DocumentWouldBlock::isGuiThread();
    if (onGui && MainThreadSignalConfig::insideBlockingInvoke()) {
        throw DocumentWouldBlock(
            "cannot wait for recompute from inside a notification the document owner is blocked on"
        );
    }
    lock.unlock();
    if (Py_IsInitialized() && PyGILState_Check()) {
        release.emplace();
    }
    lock.lock();

    if (onGui) {
        DocumentExecutionLaneGuiDispatchPumpScope pumping;
        while (activeRecomputeMatchesLocked(id) && std::chrono::steady_clock::now() < deadline) {
            lock.unlock();
            MainThreadSignalConfig::serviceMarshalledTasks(std::chrono::milliseconds(2));
            lock.lock();
        }
    }
    else {
        _recomputeFinished.wait_until(lock, deadline, [&] {
            return !activeRecomputeMatchesLocked(id);
        });
    }
    return true;
}

std::optional<DocumentRecomputeSnapshot> DocumentExecutionLane::recomputeStatus(
    DocumentRecomputeId id) const
{
    {
        std::lock_guard lock(_mutex);
        if (activeRecomputeMatchesLocked(id)) {
            // Direct coordinator handles expose computation status. The
            // command-bound facade includes presentation and lane retirement.
            return recomputeSnapshotFromObservation(*_active->snapshot.recompute);
        }
        for (const auto& [commandId, snapshot] : _terminalSnapshots) {
            static_cast<void>(commandId);
            if (snapshot.recompute && snapshot.recompute->id == id) {
                return recomputeSnapshotFromObservation(*snapshot.recompute);
            }
        }
        if (!_ownerDocumentAlive) {
            return std::nullopt;
        }
    }
    // Pin Document lifetime outside _mutex: ~LifecyclePin() acquires _mutex
    // via notifyCloseAdmissionReleased().
    const DocumentCollaborationService::LifecyclePin pin(_lifetimeGate);
    auto* owner = pin.document();
    if (!owner) {
        return std::nullopt;
    }
    {
        std::lock_guard lock(_mutex);
        if (!_ownerDocumentAlive) {
            return std::nullopt;
        }
    }
    return owner->recomputeCoordinator().status(id);
}

bool DocumentExecutionLane::cancelCommand(DocumentCommandId id, std::string reason)
{
    if (reason.empty()) {
        reason = "command cancelled";
    }
    std::optional<DocumentRecomputeId> recomputeId;
    bool ownerAlive = true;
    {
        std::lock_guard lock(_mutex);
        if (!_active || _active->id != id) {
            return false;
        }
        recomputeId = _active->recomputeId;
        ownerAlive = _ownerDocumentAlive;
    }
    // Record the caller's reason before the lane flag is visible. The owner
    // pump also calls cancel() once it sees that flag, and a generic follow-up
    // must not win the race and become the stored diagnostic.
    if (recomputeId && ownerAlive) {
        // Pin Document lifetime outside _mutex: ~LifecyclePin() acquires _mutex
        // via notifyCloseAdmissionReleased(), and owner-thread cancel() also
        // acquires nested LifecyclePins.
        const DocumentCollaborationService::LifecyclePin pin(_lifetimeGate);
        auto* owner = pin.document();
        bool pinnedOwnerAlive = owner != nullptr;
        if (pinnedOwnerAlive) {
            std::lock_guard lock(_mutex);
            pinnedOwnerAlive = _ownerDocumentAlive;
        }
        if (pinnedOwnerAlive) {
            static_cast<void>(owner->recomputeCoordinator().cancel(*recomputeId, reason));
        }
    }
    if (const auto hook = _preCancelSnapshotMutationTestHook.load(std::memory_order_acquire)) {
        hook();
    }
    {
        std::lock_guard lock(_mutex);
        if (!_active || _active->id != id) {
            return false;
        }
        _active->cancelRequested.store(true, std::memory_order_release);
        _active->snapshot.state = DocumentCommandState::Cancelling;
        _active->snapshot.diagnostic = std::move(reason);
        publishActiveSnapshotLocked(_active->snapshot);
    }
    _workAvailable.notify_one();
    return true;
}

void DocumentExecutionLane::markOwnerDocumentDestroyed() noexcept
{
    {
        std::lock_guard lock(_mutex);
        _ownerDocumentAlive = false;
    }
    _workAvailable.notify_all();
}

void DocumentExecutionLane::requestShutdown(std::string reason)
{
    {
        std::lock_guard lock(_mutex);
        if (_shutdownRequested) {
            return;
        }
        _shutdownRequested = true;
        _shutdownReason = std::move(reason);
        if (_active) {
            _active->cancelRequested.store(true, std::memory_order_release);
            _active->snapshot.state = DocumentCommandState::Cancelling;
        }
    }
    _workAvailable.notify_all();
}

void DocumentExecutionLane::joinThread()
{
    if (_thread.joinable()) {
        if (_thread.get_id() != std::this_thread::get_id()) {
            _thread.join();
        }
        else {
            _thread.detach();
        }
    }
}

void DocumentExecutionLane::detachThread()
{
    if (_thread.joinable() && _thread.get_id() != std::this_thread::get_id()) {
        _thread.detach();
    }
}

void DocumentExecutionLane::threadMain()
{
    while (true) {
        {
            std::unique_lock lock(_mutex);
            _workAvailable.wait(lock, [this] {
                return _shutdownRequested || _active.has_value()
                    || ((!_dispatchQueue.empty() || !_idleDispatchQueue.empty())
                        && (!_applicationClosing || !_ownerDocumentAlive));
            });
        }

        drainDispatchQueue(true);

        std::unique_lock lock(_mutex);
        if (_active) {
            if (!_ownerDocumentAlive) {
                std::string reason = _shutdownReason.empty() ? "document closing" : _shutdownReason;
                lock.unlock();
                completeActiveCommand(DocumentCommandState::Cancelled, std::move(reason));
                continue;
            }
            lock.unlock();
            try {
                executeActiveCommand();
            }
            catch (const Base::Exception& exception) {
                completeActiveCommand(DocumentCommandState::Failed,
                                      commandExceptionDiagnostic(exception));
            }
            catch (const std::exception& exception) {
                completeActiveCommand(DocumentCommandState::Failed,
                                      commandExceptionDiagnostic(exception));
            }
            catch (...) {
                completeActiveCommand(DocumentCommandState::Failed,
                                      "document command failed with an unknown exception");
            }
            continue;
        }

        if (_shutdownRequested) {
            break;
        }
    }
    // M5: drain any remaining queued dispatches so waiting threads are not
    // stranded with broken_promise or forever-blocked future::get().
    drainDispatchQueue(true);
}

void DocumentExecutionLane::enqueueIdleDispatch(
    std::function<void(const std::function<void()>&)> task)
{
    std::lock_guard lock(_mutex);
    if (ownerDispatchRejectedLocked()) {
        throw DocumentWouldBlock("document execution lane is closing or shutting down");
    }
    _idleDispatchQueue.push_back(std::move(task));
    _workAvailable.notify_one();
}

void DocumentExecutionLane::drainDispatchQueue(const bool allowIdleWork)
{
    while (true) {
        std::function<void(const std::function<void()>&)> task;
        std::deque<std::function<void(const std::function<void()>&)>> dropped;
        decltype(_idleDispatchQueue) droppedIdle;
        {
            std::lock_guard lock(_mutex);
            if (!_ownerDocumentAlive || (_shutdownRequested && _applicationClosing)) {
                // The document is already gone. Drop queued tasks outside _mutex
                // so their promises break instead of running against a deleted
                // Document (M5 / N3).
                dropped.swap(_dispatchQueue);
                droppedIdle.swap(_idleDispatchQueue);
                return;
            }
            if (_applicationClosing) {
                return;
            }
            auto& queue = _dispatchQueue.empty() && allowIdleWork && !_active
                ? _idleDispatchQueue
                : _dispatchQueue;
            if (queue.empty()) {
                return;
            }
            task = std::move(queue.front());
            queue.pop_front();
            ++_activeDispatchCount;
        }
        bool dispatchReleased = false;
        std::function<void()> finishDispatch = [this, &dispatchReleased] {
            if (dispatchReleased) {
                return;
            }
            dispatchReleased = true;
            {
                std::lock_guard lock(_mutex);
                --_activeDispatchCount;
            }
            _workAvailable.notify_all();
        };
        struct ActiveDispatchGuard
        {
            const std::function<void()>& finish;
            ~ActiveDispatchGuard()
            {
                finish();
            }
        } activeGuard {finishDispatch};
        {
            auto current = std::move(task);
            current(finishDispatch);
        }
    }
}

void DocumentExecutionLane::drainDispatchQueueUntil(const std::atomic<bool>& done)
{
    while (!done.load(std::memory_order_acquire)) {
        drainDispatchQueue();
        if (done.load(std::memory_order_acquire)) {
            return;
        }
        std::unique_lock lock(_mutex);
        const bool ready =
            done.load(std::memory_order_acquire) || !_dispatchQueue.empty();
#if defined(FREECAD_DOCUMENTFILEWRITER_TEST_API)
        if (!ready) {
            if (const auto hook =
                    Internal::externalWaitPredicateTestHook.load(std::memory_order_acquire)) {
                // The hook runs in the predicate-to-wait window: the predicate
                // has read false while _mutex is still held, and the wait below
                // deliberately does not re-read the flag. A completion that is
                // published outside the wait mutex loses its notification here.
                hook();
                _workAvailable.wait(lock);
                continue;
            }
        }
#endif
        if (!ready) {
            _workAvailable.wait(lock, [&] {
                return done.load(std::memory_order_acquire) || !_dispatchQueue.empty();
            });
        }
    }
}

void DocumentExecutionLane::executeActiveCommand()
{
    const auto selfPin = shared_from_this();
    static_cast<void>(selfPin);
    std::optional<std::string> ownerDestroyedReason;
    bool isRecompute = false;
    {
        std::lock_guard lock(_mutex);
        if (!_active) {
            return;
        }
        if (!_ownerDocumentAlive) {
            ownerDestroyedReason = _shutdownReason.empty() ? "document closing" : _shutdownReason;
        }
        else {
            isRecompute = _active->command.kind == DocumentCommandKind::Recompute;
        }
    }
    if (ownerDestroyedReason) {
        completeActiveCommand(DocumentCommandState::Cancelled, std::move(*ownerDestroyedReason));
        return;
    }

    if (!isRecompute) {
        if (_active->cancelRequested.load(std::memory_order_acquire)) {
            completeActiveCommand(DocumentCommandState::Cancelled, "command cancelled");
            return;
        }

        if (_active->command.kind == DocumentCommandKind::Close) {
            const std::string documentName = _document.getName();
            const bool notifyBeforeClose = _active->command.notifyBeforeClose;
            const auto reportCloseFailure = [&](const std::string& diagnostic) {
                if (notifyBeforeClose) {
                    try {
                        Base::Console().userError(
                            "Document", "Could not close document '{}': {}\n",
                            documentName, diagnostic);
                    }
                    catch (...) {
                        // Logging must not prevent publication of the terminal receipt.
                    }
                }
            };
            // Run anything already queued while the document is still alive.
            // postToOwner rejects new work for the rest of this Close.
            drainDispatchQueue();
            std::optional<Document::WriterExclusionScope> writerScope;
            // Take the writer gate and validate the revision fence under it. A
            // refusal publishes the terminal receipt.
            const auto admitCloseWriter = [&]() {
                writerScope.emplace(_document);
                if (!writerScope->acquired()) {
                    const std::string diagnostic =
                        "document writer is active; close was not executed";
                    reportCloseFailure(diagnostic);
                    completeActiveCommand(DocumentCommandState::Failed, diagnostic);
                    return false;
                }
                if (!enforceActiveCommandExpectedRevisions(*_active)) {
                    writerScope.reset();
                    completeActiveCommand(DocumentCommandState::Failed, {});
                    return false;
                }
                return true;
            };
            if (!admitCloseWriter()) {
                return;
            }
            DocumentCommandState finalState = DocumentCommandState::Failed;
            std::string finalDiagnostic = "close failed";
            // H2: Marshal Application::closeDocument to the GUI thread via
            // MainThreadSignalConfig::invoke so DocMap/_pActiveDoc stay on the GUI thread.
            // N1: admit that marshalled call, and shut the lane down only if it succeeds.
            bool closedResult = false;
            bool closeCallDone = false;
            std::string closeException;
            bool retryWhenStable = false;
        retryClose:
            MainThreadSignalConfig::invoke(
                [this, &writerScope, &documentName, &closedResult, &closeCallDone, &closeException,
                 &retryWhenStable, notifyBeforeClose]() {
                    // The GUI thread runs the close effect; its observers may update the model.
                    writerScope->transferToCurrentThread();
                    struct Admission
                    {
                        DocumentExecutionLane& lane;
                        explicit Admission(DocumentExecutionLane& lane)
                            : lane(lane)
                        {
                            lane.beginMarshalledCloseAdmission();
                        }
                        ~Admission()
                        {
                            lane.endMarshalledCloseAdmission();
                        }
                    } admission {*this};
                    try {
                        if (!_document.isClosable()) {
                            closeException = "document is not closable for the moment";
                        }
                        else {
                            if (notifyBeforeClose) {
                                GetApplication().signalBeforeCloseDocumentAdmission(_document);
                            }
                            closedResult = GetApplication().closeDocument(
                                documentName.c_str(), &retryWhenStable);
                        }
                    }
                    catch (const Base::Exception& ex) {
                        closeException = ex.what();
                    }
                    catch (const std::exception& ex) {
                        closeException = ex.what();
                    }
                    catch (...) {
                        closeException = "close failed with an unknown exception";
                    }
                    closeCallDone = true;
                },
                /*blocking=*/true);
            if (closeException.empty() && !closedResult && retryWhenStable) {
                // Another document's recompute teardown, a stable notification,
                // or an atomic presentation callback refused the close only for
                // its duration. Wait for that exact end notification instead of
                // polling or timing out. Observers that delay the close may still
                // update the model, so do not hold the writer gate while waiting;
                // take it again and validate the revision fence for the retry.
                writerScope.reset();
                if (!waitForCloseRetry(closeAdmissionNotificationCount())) {
                    completeActiveCommand(DocumentCommandState::Cancelled, "command cancelled");
                    return;
                }
                if (!admitCloseWriter()) {
                    return;
                }
                retryWhenStable = false;
                closedResult = false;
                closeCallDone = false;
                closeException.clear();
                goto retryClose;
            }
            if (!closeException.empty()) {
                finalDiagnostic = closeException;
            }
            else {
                finalState = closedResult ? DocumentCommandState::Completed
                                          : DocumentCommandState::Failed;
                finalDiagnostic = closedResult
                    ? "close completed"
                    : "close was refused; the document may be busy or unavailable";
            }
            const bool closedOk = closeException.empty() && closedResult;
            if (closedOk) {
                std::lock_guard lock(_mutex);
                _ownerDocumentAlive = false;
            }
            // The close may have destroyed the document. Release the writer gate
            // before reporting failure or publishing the terminal receipt.
            writerScope.reset();
            if (!closedOk) {
                reportCloseFailure(finalDiagnostic);
            }
            completeActiveCommand(finalState, finalDiagnostic);
            if (closedOk) {
                requestShutdown("document closed");
            }
            return;
        }

        std::optional<Document::WriterExclusionScope> writerScope(std::in_place, _document);
        if (!writerScope->acquired()) {
            completeActiveCommand(DocumentCommandState::Failed,
                                  "document writer is active; command was not executed");
            return;
        }
        if (!enforceActiveCommandExpectedRevisions(*_active)) {
            writerScope.reset();
            completeActiveCommand(DocumentCommandState::Failed, {});
            return;
        }
        try {
            const bool succeeded = executeInstantCommand(*_active);
            writerScope.reset();
            completeActiveCommand(succeeded ? DocumentCommandState::Completed
                                            : DocumentCommandState::Failed,
                                  succeeded ? "completed" : "command failed");
        }
        catch (const Base::Exception& exception) {
            writerScope.reset();
            completeActiveCommand(DocumentCommandState::Failed,
                                  commandExceptionDiagnostic(exception));
        }
        catch (const std::exception& exception) {
            writerScope.reset();
            completeActiveCommand(DocumentCommandState::Failed,
                                  commandExceptionDiagnostic(exception));
        }
        catch (...) {
            writerScope.reset();
            completeActiveCommand(DocumentCommandState::Failed,
                                  "command failed with an unknown exception");
        }
        return;
    }

    executeActiveRecompute();
}

void DocumentExecutionLane::executeActiveRecompute()
{
    while (true) {
        drainDispatchQueue();

        std::optional<std::string> cancelReason;
        bool submitNeeded = false;
        {
            std::lock_guard lock(_mutex);
            if (!_active) {
                return;
            }
            if (!_ownerDocumentAlive) {
                cancelReason = _shutdownReason.empty() ? "document closing" : _shutdownReason;
            }
            else {
                submitNeeded = !_active->recomputeSubmitted;
                if (submitNeeded && _active->cancelRequested.load(std::memory_order_acquire)) {
                    cancelReason = _shutdownRequested
                        ? (_shutdownReason.empty() ? "document closing" : _shutdownReason)
                        : _active->snapshot.diagnostic;
                }
            }
        }
        if (cancelReason) {
            completeActiveCommand(DocumentCommandState::Cancelled, std::move(*cancelReason));
            return;
        }

        if (submitNeeded) {
            std::optional<Document::WriterExclusionScope> writerScope(std::in_place, _document);
            if (!writerScope->acquired()) {
                writerScope.reset();
                completeActiveCommand(DocumentCommandState::Failed,
                                      "document writer is active; recompute was not submitted");
                return;
            }
            if (!enforceActiveCommandExpectedRevisions(*_active)) {
                writerScope.reset();
                completeActiveCommand(DocumentCommandState::Failed, {});
                return;
            }
            const auto& coalescingKey = _active->command.recompute
                ? _active->command.recompute->coalescingKey
                : std::string {};
            try {
                if (coalescingKey.starts_with(laneTestBlockingCoalescingPrefix)) {
                    const auto submittedId = submitLaneTestBlockingRecompute(
                        _document,
                        coalescingKey.substr(laneTestBlockingCoalescingPrefix.size()),
                        _active->recomputeId.value_or(0));
                    std::lock_guard lock(_mutex);
                    if (_active) {
                        _active->recomputeId = submittedId;
                        _active->recomputeSubmitted = true;
                    }
                }
                else {
                    std::vector<DocumentObject*> objects;
                    if (_active->command.recompute) {
                        objects.reserve(_active->command.recompute->featureIds.size());
                        for (const auto& featureId : _active->command.recompute->featureIds) {
                            auto* object = _document.getObject(featureId.c_str());
                            if (!object) {
                                completeActiveCommand(DocumentCommandState::Failed,
                                                      "recompute target not found: " + featureId);
                                return;
                            }
                            objects.push_back(object);
                        }
                    }

                    // Cross-document XLink inputs: reserve in stable ID order and
                    // capture revision-bound snapshots. Undeclared live references
                    // are rejected as Unsupported before recompute starts.
                    {
                        std::vector<DocumentRevisionIdentityBinding> foreign;
                        std::vector<DocumentRevisionKey> structureKeys {
                            DocumentRevisionKey::documentStructure()};
                        for (auto* object : objects) {
                            if (!object) {
                                continue;
                            }
                            for (auto* linked :
                                 object->getOutList(DocumentObject::OutListNoHidden)) {
                                if (!linked || !linked->getDocument()
                                    || linked->getDocument() == &_document) {
                                    continue;
                                }
                                if (auto identity =
                                        linked->getDocument()
                                            ->collaborationRevisions()
                                            .documentIdentity()) {
                                    foreign.push_back(*identity);
                                    static_cast<void>(captureCrossDocumentSnapshot(
                                        *linked->getDocument(), structureKeys));
                                }
                            }
                        }
                        if (!foreign.empty()) {
                            const bool declaresSnapshots =
                                _active->command.recompute
                                && _active->command.recompute->declaresCrossDocumentSnapshots;
                            const auto dependencyKind = declaresSnapshots
                                ? DocumentCrossDocumentDependencyKind::DeclaredSnapshot
                                : DocumentCrossDocumentDependencyKind::UndeclaredLiveReference;
                            const auto reservation =
                                tryReserveDocumentsForCrossDocumentCommand(
                                    foreign,
                                    dependencyKind);
                            if (reservation.result
                                == DocumentCrossDocumentReservationResult::Unsupported) {
                                writerScope.reset();
                                completeActiveCommand(
                                    DocumentCommandState::Failed,
                                    reservation.diagnostic.empty()
                                        ? "cross-document live references are Unsupported"
                                        : reservation.diagnostic);
                                return;
                            }
                            if (reservation.result
                                == DocumentCrossDocumentReservationResult::Busy
                                || reservation.result
                                    == DocumentCrossDocumentReservationResult::Conflict) {
                                writerScope.reset();
                                completeActiveCommand(
                                    DocumentCommandState::Failed,
                                    reservation.diagnostic.empty()
                                        ? "cross-document reservation failed"
                                        : reservation.diagnostic);
                                return;
                            }
                            if (reservation.result
                                == DocumentCrossDocumentReservationResult::Reserved) {
                                std::lock_guard lock(_mutex);
                                if (_active) {
                                    _active->crossDocumentReservations =
                                        reservation.reservedInOrder;
                                }
                            }
                        }
                    }

                    const bool force = _active->command.recompute
                        && _active->command.recompute->force;
                    const int options = _active->command.recompute
                        ? _active->command.recompute->options
                        : 0;
                    DocumentRecomputeId admissionId {0};
                    if (_active->snapshot.recompute && _active->snapshot.recompute->id != 0) {
                        admissionId = static_cast<DocumentRecomputeId>(
                            _active->snapshot.recompute->id);
                    }
                    auto handle = _document.recomputeAsync(
                        objects,
                        force,
                        options,
                        RecomputeVenue::OwnerThread,
                        admissionId,
                        _active->command.expectedRevisions);
                    const auto submittedId = handle->id();
                    std::lock_guard lock(_mutex);
                    if (_active) {
                        _active->recomputeId = submittedId;
                        _active->recomputeSubmitted = true;
                    }
                }
                touchWatchdogProgress(*_active);
            }
            catch (const Base::Exception& exception) {
                writerScope.reset();
                completeActiveCommand(DocumentCommandState::Failed,
                                      commandExceptionDiagnostic(exception));
                return;
            }
            catch (const std::exception& exception) {
                writerScope.reset();
                completeActiveCommand(DocumentCommandState::Failed,
                                      commandExceptionDiagnostic(exception));
                return;
            }
            catch (...) {
                writerScope.reset();
                completeActiveCommand(DocumentCommandState::Failed,
                                      "recompute submission failed with an unknown exception");
                return;
            }
        }

        try {
            pumpActiveRecompute(*_active);
        }
        catch (const Base::Exception& exception) {
            completeActiveCommand(DocumentCommandState::Failed,
                                  commandExceptionDiagnostic(exception));
            return;
        }
        catch (const std::exception& exception) {
            completeActiveCommand(DocumentCommandState::Failed,
                                  commandExceptionDiagnostic(exception));
            return;
        }
        catch (...) {
            completeActiveCommand(DocumentCommandState::Failed,
                                  "recompute polling failed with an unknown exception");
            return;
        }

        if (!_active || !_active->recomputeId || !_active->recomputeSubmitted) {
            return;
        }

        const auto recomputeSnapshot =
            _document.recomputeCoordinator().status(_active->recomputeId.value());
        if (!recomputeSnapshot) {
            completeActiveCommand(DocumentCommandState::Failed,
                                  "recompute result is unavailable");
            return;
        }

        if (recomputeSnapshot->terminal()) {
            // PartialFailure and Cancelled publish the same notifications as
            // Completed. RecomputeHandle::finalizeIfTerminal uses this claim,
            // so a handle wait on the same id cannot publish a second time.
            // A rolled-back feature is not Committed in the snapshot, and
            // finalizeDetachedRecompute only announces Committed nodes.
            if (_document.recomputeCoordinator().claimPresentationFinalization(
                    _active->recomputeId.value())) {
                try {
                    _document.finalizeDetachedRecompute(*recomputeSnapshot);
                }
                catch (const Base::Exception& exception) {
                    completeActiveCommand(DocumentCommandState::Failed,
                                          commandExceptionDiagnostic(exception));
                    return;
                }
                catch (const std::exception& exception) {
                    completeActiveCommand(DocumentCommandState::Failed,
                                          commandExceptionDiagnostic(exception));
                    return;
                }
                catch (...) {
                    completeActiveCommand(DocumentCommandState::Failed,
                                          "presentation finalization failed with an unknown exception");
                    return;
                }
            }
            const auto commandState = mapRecomputeState(recomputeSnapshot->state);
            completeActiveCommand(commandState, recomputeSnapshot->diagnostic);
            return;
        }

        {
            std::lock_guard lock(_mutex);
            if (!_ownerDocumentAlive) {
                cancelReason = _shutdownReason.empty() ? "document closing" : _shutdownReason;
            }
        }
        if (cancelReason) {
            completeActiveCommand(DocumentCommandState::Cancelled, std::move(*cancelReason));
            return;
        }

        drainDispatchQueue();
        std::this_thread::sleep_for(1ms);
    }
}

bool DocumentExecutionLane::enforceActiveCommandExpectedRevisions(ActiveCommand& command)
{
    auto fence = checkExpectedRevisionFence(_document, command.command.expectedRevisions);
    if (fence.status == ExpectedRevisionFenceStatus::Matched) {
        return true;
    }
    {
        std::lock_guard lock(_mutex);
        _active->snapshot.conflicts = std::move(fence.conflicts);
        _active->snapshot.diagnostic = std::move(fence.diagnostic);
    }
    return false;
}

bool DocumentExecutionLane::executeInstantCommand(ActiveCommand& command)
{
    switch (command.command.kind) {
        case DocumentCommandKind::Undo: {
            const int steps = command.command.transaction ? command.command.transaction->steps : 1;
            if (steps <= 0) {
                return false;
            }
            Internal::PreparedLabelReferenceUpdates::ReplayMode mode(
                !command.command.transaction || command.command.transaction->grouped);
            for (int step = 0; step < steps; ++step) {
                if (!_document.undo()) {
                    return false;
                }
            }
            return true;
        }
        case DocumentCommandKind::Redo: {
            const int steps = command.command.transaction ? command.command.transaction->steps : 1;
            if (steps <= 0) {
                return false;
            }
            Internal::PreparedLabelReferenceUpdates::ReplayMode mode(
                !command.command.transaction || command.command.transaction->grouped);
            for (int step = 0; step < steps; ++step) {
                if (!_document.redo()) {
                    return false;
                }
            }
            return true;
        }
        case DocumentCommandKind::Save:
            if (command.command.save && command.command.save->saveAs
                && !command.command.save->targetPath.empty()) {
                auto outcome = std::make_shared<DocumentSaveOutcome>(_document.saveAsWithOutcome(
                    command.command.save->targetPath.c_str(),
                    command.command.save->overwrite,
                    command.command.save->expectedDestinationSha256));
                command.saveOutcome = outcome;
                return outcome->succeeded();
            }
            // M10: Canonical save with no file name fails with a clear diagnostic.
            if (!command.command.save || !command.command.save->saveAs) {
                const char* fn = _document.FileName.getValue();
                if (!fn || *fn == '\0') {
                    throw Base::ValueError(
                        "document has no file name; use Save As");
                }
            }
            command.saveOutcome = std::make_shared<DocumentSaveOutcome>(_document.saveWithOutcome());
            return command.saveOutcome->succeeded();
        case DocumentCommandKind::Close:
            return false;
        case DocumentCommandKind::Edit: {
            if (!command.command.edit) {
                return false;
            }

            // M2: Resolve stable object identities once before opening a transaction.
            std::unordered_map<std::string, DocumentObject*> resolvedObjects;
            for (const auto& propertyValue : command.command.edit->propertyValues) {
                if (!propertyValue.stableObjectIdentity.empty()
                    && resolvedObjects.count(propertyValue.stableObjectIdentity) == 0) {
                    DocumentObject* object = nullptr;
                    for (auto* candidate : _document.getObjects()) {
                        // Do not swallow lookup exceptions (M2).
                        if (_document.collaborationObjectIdentity(*candidate)
                            == propertyValue.stableObjectIdentity) {
                            object = candidate;
                            break;
                        }
                    }
                    resolvedObjects[propertyValue.stableObjectIdentity] = object;
                }
            }

            // The submitted edit owns its transaction, including its undo label.
            // operationId remains an internal token, not an Undo menu label.
            // Transaction control goes through the commit coordinator.
            auto& collaboration = _document.collaborationService();
            const auto& edit = *command.command.edit;
            const int transactionId = collaboration.openMutationTransaction(
                edit.transactionLabel.empty() ? "Edit" : edit.transactionLabel, 0);
            if (transactionId == 0) {
                return false;
            }
            bool transactionCommitted = false;
            struct TxGuard
            {
                DocumentCollaborationService& collaboration;
                bool& committed;
                ~TxGuard()
                {
                    if (!committed) {
                        try {
                            collaboration.abortApplicationTransaction();
                        }
                        catch (...) {
                        }
                    }
                }
            } txGuard {collaboration, transactionCommitted};

            for (const auto& propertyValue : command.command.edit->propertyValues) {
                App::Property* property = nullptr;
                if (propertyValue.stableObjectIdentity.empty()) {
                    property = _document.getPropertyByName(propertyValue.propertyName.c_str());
                }
                else {
                    auto* object = resolvedObjects[propertyValue.stableObjectIdentity];
                    if (!object) {
                        return false;
                    }
                    property = object->getPropertyByName(propertyValue.propertyName.c_str());
                }
                if (!property) {
                    return false;
                }
                std::unique_ptr<Property> copied(
                    static_cast<Property*>(property->getTypeId().createInstance()));
                if (!copied) {
                    return false;
                }
                // Built-in choices are not part of the copied value, only their index is.
                if (copied->isDerivedFrom<PropertyEnumeration>()) {
                    copied->Paste(*property);
                }
                std::istringstream stream(propertyValue.copiedValue);
                copied->restoreFromStream(stream);
                property->Paste(*copied);
            }
            // Automatic updates belong to the admitted mutation, so closing or
            // destroying its GUI editor cannot lose the recompute or split undo.
            if (edit.recomputeAfterEdit && _document.isTouched()) {
                static_cast<void>(_document.recompute());
            }
            if (!collaboration.commitApplicationTransaction()) {
                return false;
            }
            transactionCommitted = true;
            return true;
        }
        default:
            return false;
    }
}

void DocumentExecutionLane::pumpActiveRecompute(ActiveCommand& command)
{
    if (!command.recomputeSubmitted || !command.recomputeId) {
        return;
    }

    if (command.cancelRequested.load(std::memory_order_acquire)) {
        static_cast<void>(_document.recomputeCoordinator().cancel(
            *command.recomputeId,
            "document command cancelled"));
    }

    static_cast<void>(_document.recomputeCoordinator().poll(*command.recomputeId));
    const auto recomputeSnapshot = _document.recomputeCoordinator().status(*command.recomputeId);
    if (!recomputeSnapshot) {
        return;
    }

    if (const auto hook = _prePumpSnapshotCaptureTestHook.load(std::memory_order_acquire)) {
        hook();
    }

    // commandStatus() copies command.snapshot from other threads under _mutex,
    // and cancelCommand()/requestShutdown() mutate command.snapshot under _mutex,
    // so capture the source snapshot and comparison values under _mutex, update
    // the local copy outside the lock, and publish it under the lock.
    // The coordinator can already be terminal here. Publishing that as the
    // command state would let status()/done() return before
    // finalizeDetachedRecompute and completeActiveCommand. Keep the command
    // Running, Cancelling, or Stalled; progress and the recompute observation
    // still advance. completeActiveCommand is what publishes Completed,
    // Failed, or Cancelled.
    DocumentCommandSnapshot snapshot;
    double previousProgress = 0.0;
    std::size_t previousCompleted = 0;
    DocumentCommandRecomputeState previousRecomputeState = DocumentCommandRecomputeState::Running;
    {
        std::lock_guard lock(_mutex);
        snapshot = command.snapshot;
        previousProgress = snapshot.progress;
        previousCompleted = snapshot.recompute
            ? snapshot.recompute->completedFeatures
            : std::size_t {0};
        previousRecomputeState = snapshot.recompute
            ? snapshot.recompute->state
            : DocumentCommandRecomputeState::Running;
        if (const auto hook = _pumpSnapshotCaptureTestHook.load(std::memory_order_acquire)) {
            hook();
        }
    }

    snapshot.progress = recomputeSnapshot->progress;
    snapshot.diagnostic = recomputeSnapshot->diagnostic;
    snapshot.conflicts = recomputeSnapshot->conflicts;
    snapshot.recompute = makeRecomputeObservation(*recomputeSnapshot);
    const bool cancelRequested = command.cancelRequested.load(std::memory_order_acquire);
    if (!recomputeSnapshot->terminal()) {
        snapshot.state = mapRecomputeState(recomputeSnapshot->state);
    }
    else if (cancelRequested || snapshot.state == DocumentCommandState::Cancelling) {
        snapshot.state = DocumentCommandState::Cancelling;
    }
    else if (snapshot.state != DocumentCommandState::Stalled) {
        snapshot.state = DocumentCommandState::Running;
    }

    const bool progressChanged = previousProgress != snapshot.progress
        || (snapshot.recompute && previousCompleted != snapshot.recompute->completedFeatures)
        || (snapshot.recompute && previousRecomputeState != snapshot.recompute->state);
    if (progressChanged) {
        touchWatchdogProgress(command);
    }
    updateWatchdogState(snapshot);
    if (const auto hook = _prePublishActiveSnapshotTestHook.load(std::memory_order_acquire)) {
        hook();
    }
    publishActiveSnapshot(snapshot);

    if (_telemetry) {
        DocumentExecutionProgressSnapshot progress;
        // The command is still active until completeActiveCommand. Coordinator
        // terminal must not clear the progress flag before finalization.
        progress.active = true;
        progress.fraction = recomputeSnapshot->progress;
        progress.phase = documentRecomputeStateName(recomputeSnapshot->state);
        progress.operationId = documentCommandKindName(command.command.kind);
        progress.lastProgressEpochMilliseconds = command.lastProgressEpochMilliseconds;
        _telemetry->updateProgress(progress);
    }
}

void DocumentExecutionLane::completeActiveCommand(DocumentCommandState state,
                                                    std::string diagnostic)
{
    {
        std::lock_guard lock(_mutex);
        if (!_active) {
            return;
        }

        if (!_active->crossDocumentReservations.empty()) {
            releaseCrossDocumentReservations(_active->crossDocumentReservations);
            _active->crossDocumentReservations.clear();
        }

        _active->snapshot.state = state;
        if (!diagnostic.empty()) {
            _active->snapshot.diagnostic = std::move(diagnostic);
        }
        // A terminal command result is authoritative for its recompute observation.
        if (_active->snapshot.recompute) {
            auto& recompute = *_active->snapshot.recompute;
            if (state == DocumentCommandState::Failed) {
                recompute.state = DocumentCommandRecomputeState::PartialFailure;
                recompute.diagnostic = _active->snapshot.diagnostic;
            }
            else if (state == DocumentCommandState::Cancelled) {
                recompute.state = DocumentCommandRecomputeState::Cancelled;
                recompute.diagnostic = _active->snapshot.diagnostic;
            }
        }
        if (_telemetry) {
            _telemetry->endWatchdog();
            _telemetry->clearProgress();
        }
        // Make the archived save outcome available before observers can see a
        // terminal lane snapshot. The archive also retains the terminal snapshot
        // for command handles that outlive the lane.
        const auto receipt = getTerminalArchive().add(_identity.documentInstanceId,
                                                     _active->id,
                                                     _active->snapshot,
                                                     std::move(_active->saveOutcome));
        if (receipt) {
            try {
                rememberTerminalSnapshotLocked(_active->id, *receipt->terminal);
            }
            catch (...) {
                // Receipt publication already succeeded; lane history is best effort.
            }
        }
        else {
            rememberTerminalSnapshotLocked(_active->id, _active->snapshot);
        }
        _active.reset();
        _recomputeFinished.notify_all();
        _workAvailable.notify_all();
    }
    if (const auto hook = _terminalSnapshotVisibleTestHook.load(std::memory_order_acquire)) {
        hook();
    }
}

void DocumentExecutionLane::publishActiveSnapshotLocked(
    const DocumentCommandSnapshot& snapshot)
{
    if (!_active || _active->id != snapshot.id) {
        return;
    }
    _active->snapshot = snapshot;
}

void DocumentExecutionLane::publishActiveSnapshot(const DocumentCommandSnapshot& snapshot)
{
    std::lock_guard lock(_mutex);
    if (!_active || _active->id != snapshot.id) {
        return;
    }
    auto merged = snapshot;
    // pumpActiveRecompute can publish an observation captured before cancel
    // recorded its reason. Do not let that empty diagnostic or a regression
    // back to Running erase the cancellation the caller already observed.
    if (_active->cancelRequested.load(std::memory_order_relaxed)) {
        const bool incomingTerminal = merged.state == DocumentCommandState::Completed
            || merged.state == DocumentCommandState::Failed
            || merged.state == DocumentCommandState::Cancelled;
        if (!incomingTerminal
            && _active->snapshot.state == DocumentCommandState::Cancelling) {
            merged.state = DocumentCommandState::Cancelling;
        }
        if (merged.diagnostic.empty() && !_active->snapshot.diagnostic.empty()) {
            merged.diagnostic = _active->snapshot.diagnostic;
        }
    }
    publishActiveSnapshotLocked(merged);
}

void DocumentExecutionLane::touchWatchdogProgress(ActiveCommand& command)
{
    const auto epoch = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
    {
        std::lock_guard lock(_mutex);
        command.lastProgressEpochMilliseconds = epoch;
    }
    if (_telemetry) {
        _telemetry->touchWatchdogProgress();
    }
}

void DocumentExecutionLane::rememberTerminalSnapshotLocked(
    DocumentCommandId id,
    const DocumentCommandSnapshot& snapshot)
{
    constexpr std::size_t kCap = 64;
    const auto existing = _terminalSnapshots.find(id);
    if (existing != _terminalSnapshots.end()) {
        existing->second = snapshot;
        return;
    }
    _terminalOrder.push_back(id);
    _terminalSnapshots.emplace(id, snapshot);
    while (_terminalOrder.size() > kCap) {
        const auto oldest = _terminalOrder.front();
        _terminalOrder.pop_front();
        _terminalSnapshots.erase(oldest);
    }
}

void DocumentExecutionLane::updateWatchdogState(DocumentCommandSnapshot& snapshot)
{
    if (!_telemetry) {
        return;
    }
    const auto telemetrySnapshot = _telemetry->snapshot();
    if (!telemetrySnapshot.watchdog.stalled()) {
        return;
    }
    if (snapshot.state == DocumentCommandState::Running) {
        snapshot.state = DocumentCommandState::Stalled;
        snapshot.diagnostic = telemetrySnapshot.watchdog.diagnostic.empty()
            ? "document execution stalled without progress"
            : telemetrySnapshot.watchdog.diagnostic;
    }
}

DocumentRecomputeSnapshot DocumentExecutionLane::recomputeSnapshotFromObservation(
    const DocumentCommandRecomputeObservation& observation) const
{
    return Internal::recomputeSnapshotFromObservation(observation);
}

DocumentCommandRecomputeObservation DocumentExecutionLane::makeRecomputeObservation(
    const DocumentRecomputeSnapshot& recompute) const
{
    DocumentCommandRecomputeObservation observation;
    observation.id = recompute.id;
    observation.state = static_cast<DocumentCommandRecomputeState>(
        static_cast<int>(recompute.state));
    observation.completedFeatures = recompute.completedFeatures;
    observation.failedFeatures = recompute.failedFeatures;
    observation.totalFeatures = recompute.totalFeatures;
    observation.ownerThreadFeatures = recompute.ownerThreadFeatures;
    observation.progress = recompute.progress;
    observation.diagnostic = recompute.diagnostic;
    observation.conflicts = recompute.conflicts;
    observation.features.reserve(recompute.features.size());
    for (const auto& feature : recompute.features) {
        DocumentCommandRecomputeFeatureObservation copied;
        copied.featureId = feature.featureId;
        copied.state = static_cast<DocumentCommandRecomputeFeatureState>(
            static_cast<int>(feature.state));
        copied.diagnostic = feature.diagnostic;
        copied.executed = feature.executed;
        copied.ownerThreadExecution = feature.ownerThreadExecution;
        copied.conflicts = feature.conflicts;
        observation.features.push_back(std::move(copied));
    }
    return observation;
}

DocumentExecutionBusyRejectionKind DocumentExecutionLane::busyKind(
    DocumentCommandKind kind) const noexcept
{
    switch (kind) {
        case DocumentCommandKind::Edit:
            return DocumentExecutionBusyRejectionKind::Edit;
        case DocumentCommandKind::Undo:
            return DocumentExecutionBusyRejectionKind::Undo;
        case DocumentCommandKind::Redo:
            return DocumentExecutionBusyRejectionKind::Redo;
        case DocumentCommandKind::Save:
            return DocumentExecutionBusyRejectionKind::Save;
        case DocumentCommandKind::Close:
            return DocumentExecutionBusyRejectionKind::Close;
        case DocumentCommandKind::Recompute:
            return DocumentExecutionBusyRejectionKind::CommandAdmission;
        default:
            return DocumentExecutionBusyRejectionKind::Other;
    }
}

void DocumentExecutionLane::recordBusyRejection(DocumentCommandKind kind)
{
    if (_telemetry) {
        _telemetry->recordBusyRejection(busyKind(kind));
    }
    DocumentExecutionTelemetry::instance().publishProcessSnapshot();
}

}  // namespace App

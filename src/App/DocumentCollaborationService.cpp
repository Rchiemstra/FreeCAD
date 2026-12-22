// SPDX-License-Identifier: LGPL-2.1-or-later

#include "DocumentCollaborationService.h"

#include "DocumentExecutionLane.h"

#include "Application.h"
#include "CollaborativeSetPropertyOperation.h"
#include "Document.h"
#include "DocumentExecutionLane.h"
#include "DocumentObject.h"
#include "GenericIsolatedRecompute.h"
#include "NativeRecomputeErrors.h"
#include "MainThreadSignal.h"
#include "MutationClassification.h"
#include "private/PreparedLabelReferenceUpdates.h"

#include <Base/Exception.h>
#include <Base/Interpreter.h>
#include <Base/Uuid.h>

#include <boost/scope_exit.hpp>

#include <algorithm>
#include <exception>
#include <new>
#include <optional>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace
{

constexpr App::PreparedEditExecutionId IsolatedExecutionBit =
    App::PreparedEditExecutionId {1} << 63;

// A serialized extension callback retains an outer document lock. Nested
// commits must return their admission refusal rather than wait with that
// lock held, including when the nested call targets another document.
thread_local bool serializedCompatibilityCallbackActive {false};

class SerializedCompatibilityCallbackScope final
{
public:
    SerializedCompatibilityCallbackScope() noexcept
        : _previous(std::exchange(serializedCompatibilityCallbackActive, true))
    {}

    ~SerializedCompatibilityCallbackScope() noexcept
    {
        serializedCompatibilityCallbackActive = _previous;
    }

private:
    bool _previous;
};

App::DocumentCommitResult preserveSerializedCallbackAdmission(
    App::DocumentCommitResult result)
{
    if (serializedCompatibilityCallbackActive) {
        result.presentationAdmissionDeferred = false;
    }
    return result;
}

App::PreparedEditExecutionId publicGeometryExecutionId(const App::GeometryJobId id)
{
    if (id == 0 || (id & IsolatedExecutionBit) != 0) {
        throw std::overflow_error("geometry job identity exceeds collaboration range");
    }
    return id | IsolatedExecutionBit;
}

bool isGeometryExecution(const App::PreparedEditExecutionId id) noexcept
{
    return (id & IsolatedExecutionBit) != 0;
}

App::GeometryJobId geometryJobId(const App::PreparedEditExecutionId id) noexcept
{
    return id & ~IsolatedExecutionBit;
}

App::PreparedEditExecutionStatus preparationStatus(const App::GeometryJobState state)
{
    switch (state) {
        case App::GeometryJobState::Queued:
            return App::PreparedEditExecutionStatus::Queued;
        case App::GeometryJobState::Running:
        case App::GeometryJobState::Cancelling:
            return App::PreparedEditExecutionStatus::Running;
        case App::GeometryJobState::Completed:
            return App::PreparedEditExecutionStatus::Completed;
        case App::GeometryJobState::Cancelled:
            return App::PreparedEditExecutionStatus::Cancelled;
        case App::GeometryJobState::DeadlineExceeded:
        case App::GeometryJobState::WorkerCrashed:
        case App::GeometryJobState::WorkerOutOfMemory:
        case App::GeometryJobState::Failed:
            return App::PreparedEditExecutionStatus::Failed;
    }
    return App::PreparedEditExecutionStatus::Failed;
}

std::vector<App::DocumentRevisionKey> canonicalKeys(
    std::vector<App::DocumentRevisionKey> keys)
{
    if (std::ranges::any_of(keys, [](const auto& key) { return !key.valid(); })) {
        throw std::invalid_argument("snapshot revision key is invalid");
    }
    std::sort(keys.begin(), keys.end(), [](const auto& left, const auto& right) {
        return left < right;
    });
    if (std::ranges::adjacent_find(keys) != keys.end()) {
        throw std::invalid_argument("snapshot revision keys contain a duplicate");
    }
    return keys;
}

std::vector<App::DocumentRevisionObservation> captureExpectedForDependencies(
    const App::Document& document,
    const std::vector<App::DocumentRevisionKey>& dependencyUnion,
    const std::vector<App::DocumentRevisionObservation>* expectedRevisionFence)
{
    if (expectedRevisionFence == nullptr || expectedRevisionFence->empty()) {
        return document.collaborationRevisions().capture(dependencyUnion);
    }
    std::unordered_map<App::DocumentRevisionKey,
                       App::DocumentRevision,
                       App::DocumentRevisionKeyHash>
        fencedRevisions;
    fencedRevisions.reserve(expectedRevisionFence->size());
    for (const auto& observation : *expectedRevisionFence) {
        if (!observation.key.valid()) {
            throw std::invalid_argument("expected revision fence contains an invalid key");
        }
        const auto [inserted, unique] =
            fencedRevisions.emplace(observation.key, observation.revision);
        if (!unique) {
            throw std::invalid_argument("expected revision fence contains duplicate keys");
        }
    }
    std::vector<App::DocumentRevisionObservation> expected;
    expected.reserve(dependencyUnion.size());
    for (const auto& key : dependencyUnion) {
        const auto found = fencedRevisions.find(key);
        if (found != fencedRevisions.end()) {
            expected.emplace_back(key, found->second);
        }
        else {
            expected.emplace_back(key, document.collaborationRevisions().current(key));
        }
    }
    return expected;
}

bool setterBlocksSynchronousCommit(const App::Document& document)
{
    // The owner cannot drain a setter that is waiting for its dispatch.
    return !document.isCollaborationOwnerThread()
        && App::Internal::callerHasAmbientPropertySetter();
}

App::DocumentCommitResult rejectedCommit(App::DocumentCommitStatus status,
                                         const App::PreparedEdit& edit,
                                         std::string message)
{
    App::DocumentCommitResult result;
    result.status = status;
    result.operationId = edit.operationId();
    result.message = std::move(message);
    return result;
}

App::DocumentCommitResult rejectedCompatibilityCommit(App::DocumentCommitStatus status,
                                                       std::string operationId,
                                                       std::string message)
{
    App::DocumentCommitResult result;
    result.status = status;
    result.operationId = std::move(operationId);
    result.message = std::move(message);
    return result;
}

class CompatibilityMutationOperation final : public App::CollaborativeOperation
{
public:
    CompatibilityMutationOperation(
        App::CollaborationCompatibilityCallback callback,
        App::CollaborationCompatibilityPostcondition postcondition,
        std::string transactionLabel = {})
        : _callback(std::move(callback))
        , _postcondition(std::move(postcondition))
        , _transactionLabel(std::move(transactionLabel))
    {}

    [[nodiscard]] std::string_view typeId() const noexcept override
    {
        return "App.LegacyCompatibilityMutation.v1";
    }

    void apply(App::Document&) const override
    {
        _callback();
    }

    [[nodiscard]] App::CollaborativePostconditionResult
    checkPostcondition(const App::Document&) const override
    {
        if (!_postcondition) {
            return {true, {}};
        }
        return {_postcondition(), "compatibility mutation postcondition was not satisfied"};
    }

    [[nodiscard]] std::string_view transactionLabel() const noexcept override
    {
        return _transactionLabel;
    }

private:
    App::CollaborationCompatibilityCallback _callback;
    App::CollaborationCompatibilityPostcondition _postcondition;
    std::string _transactionLabel;
};

}  // namespace

using namespace App;

bool DocumentCollaborationService::collaborationOwnerThread(
    const Document& document) noexcept
{
    return document.isCollaborationOwnerThread();
}

std::optional<DocumentCommitResult>
DocumentCollaborationService::rejectSerializedCompatibilityDispatch(
    std::string operationId) const
{
    if (!serializedCompatibilityCallbackActive || _document.isCollaborationOwnerThread()) {
        return std::nullopt;
    }
    // The caller retains another document's serialization lock. Its context
    // cannot be lost in a foreign owner hop that may await a GUI refresh.
    return rejectedCompatibilityCommit(
        DocumentCommitStatus::Busy,
        std::move(operationId),
        "a serialized compatibility callback cannot dispatch a foreign document commit");
}

template<typename Result, typename Callable>
Result DocumentCollaborationService::invokeOnDocumentThread(Callable&& callable)
{
    if (!MainThreadSignalConfig::hasHooks() || MainThreadSignalConfig::isMainThread()) {
        return std::forward<Callable>(callable)();
    }

    std::optional<Result> result;
    std::exception_ptr failure;
    {
        std::optional<Base::PyGILStateRelease> release;
        if (Py_IsInitialized() && PyGILState_Check()) {
            release.emplace();
        }
        MainThreadSignalConfig::invoke(
            [&] {
                try {
                    result.emplace(std::forward<Callable>(callable)());
                }
                catch (...) {
                    failure = std::current_exception();
                }
            },
            true);
    }
    if (failure) {
        std::rethrow_exception(failure);
    }
    if (!result) {
        throw std::runtime_error("main-thread collaboration dispatch returned no result");
    }
    return std::move(*result);
}

template<typename Result, typename Callable>
Result DocumentCollaborationService::invokeCollaborationOnDocumentThread(
    Document& document,
    Callable&& callable)
{
    if (collaborationOwnerThread(document)) {
        return std::forward<Callable>(callable)();
    }
    if (auto* lane = document.executionLane()) {
        DocumentWouldBlock::throwIfGuiThread(
            "DocumentCollaborationService::invokeCollaborationOnDocumentThread()",
            "DocumentHandle::trySubmit() / async document APIs");
        return lane->dispatchToOwner(std::forward<Callable>(callable));
    }
    if (!MainThreadSignalConfig::hasHooks()) {
        throw Base::RuntimeError(
            "off-owner collaboration work requires a document-thread dispatcher");
    }
    Internal::SetterOwnerDispatchScope setterOwnerDispatch(document);
    return DocumentCollaborationService::invokeOnDocumentThread<Result>(std::forward<Callable>(callable));
}

DocumentCollaborationService::LifecyclePin::LifecyclePin(
    const DocumentCollaborationService& service)
    : LifecyclePin(service.lifetimeGate())
{}

DocumentCollaborationService::LifecyclePin::LifecyclePin(
    std::shared_ptr<Internal::CollaborationServiceLifetimeGate> gate)
    : LifecyclePin(std::move(gate), std::nullopt)
{}

DocumentCollaborationService::LifecyclePin::LifecyclePin(
    std::shared_ptr<Internal::CollaborationServiceLifetimeGate> gate,
    std::optional<const Document*> expectedDocument)
    : _gate(std::move(gate))
{
    if (!_gate) {
        return;
    }
    {
        std::lock_guard lock(_gate->mutex);
        if (_gate->sealed) {
            return;
        }
        if (expectedDocument.has_value()
            && (*expectedDocument == nullptr
                || *expectedDocument != _gate->document)) {
            return;
        }
        _document = _gate->document;
        const auto insertOwner = [&] {
#if defined(FREECAD_DOCUMENTFILEWRITER_TEST_API)
            if (!_gate->accessOwners.contains(std::this_thread::get_id())
                && _failNextLifecycleOwnerInsertForTesting.exchange(false)) {
                throw std::bad_alloc();
            }
#endif
            return _gate->accessOwners.try_emplace(std::this_thread::get_id(), 0).first;
        };
        // The entire insertion, including the injected failure at that
        // boundary, precedes either count change.
        const auto owner = insertOwner();
        ++owner->second;
        ++_gate->activeAccesses;
    }
    _pinned = true;
    try {
        if (const auto hook = _postLifecycleAdmissionTestHook.load(
                std::memory_order_acquire)) {
            hook();
        }
    }
    catch (...) {
        // A constructor that throws has no destructor; release its admission
        // before propagating a failing post-admission hook.
        release();
        throw;
    }
}

std::shared_ptr<App::DocumentCollaborationService::LifecyclePin>
App::DocumentCollaborationService::LifecyclePin::acquireForXLink(
    std::shared_ptr<Internal::CollaborationServiceLifetimeGate> gate,
    std::optional<const Document*> expectedDocument)
{
    auto pin = std::make_shared<LifecyclePin>(std::move(gate), expectedDocument);
    if (!pin->document()) {
        throw Base::RuntimeError("Linked document is closing");
    }
    return pin;
}

DocumentCollaborationService::LifecyclePin::~LifecyclePin()
{
    release();
}

void DocumentCollaborationService::LifecyclePin::release() noexcept
{
    if (!_pinned) {
        return;
    }
    // Retain the notification target before releasing the last access. A GUI
    // close may destroy the document as soon as activeAccesses reaches zero.
    const auto* laneRaw = _document ? _document->executionLane() : nullptr;
    const auto lane = laneRaw ? laneRaw->shared_from_this() : nullptr;
    {
        std::lock_guard lock(_gate->mutex);
        const auto owner = _gate->accessOwners.find(std::this_thread::get_id());
        if (owner == _gate->accessOwners.end() || _gate->activeAccesses == 0) {
            return;
        }
        if (--owner->second == 0) {
            _gate->accessOwners.erase(owner);
        }
        --_gate->activeAccesses;
        _gate->changed.notify_all();
    }
    _pinned = false;
    if (lane) {
        lane->notifyCloseAdmissionReleased();
    }
}

DocumentCollaborationService::LifecyclePin::operator bool() const noexcept
{
    return _pinned;
}

DocumentCollaborationService::LifecyclePin
DocumentCollaborationService::pinDocumentAccess() const
{
    return LifecyclePin(*this);
}

std::shared_ptr<Internal::CollaborationServiceLifetimeGate>
DocumentCollaborationService::lifetimeGate() const
{
    return GetApplication().collaborationServiceLifetimeGate(*this);
}

bool DocumentCollaborationService::closeAdmissionActive() const noexcept
{
    const auto gate = lifetimeGate();
    if (!gate) {
        return false;
    }
    std::lock_guard lock(gate->mutex);
    return gate->activeAccesses != 0;
}

DocumentCollaborationService::DocumentCollaborationService(Document& document)
    : _document(document)
    , _coordinator(document)
{
    ensureCollaborativeSetPropertyOperationRegistered();
    GetApplication().registerCollaborationServiceLifetime(*this);
}

DocumentCollaborationService::~DocumentCollaborationService()
{
    std::vector<PreparedEditExecutionId> preparationIds;
    {
        std::lock_guard lock(_preparationMutex);
        preparationIds.reserve(_pendingDetachedPreparations.size());
        for (const auto& [executionId, pending] : _pendingDetachedPreparations) {
            static_cast<void>(pending);
            preparationIds.push_back(executionId);
        }
        _pendingDetachedPreparations.clear();
    }

    for (const auto executionId : preparationIds) {
        if (isGeometryExecution(executionId)) {
            static_cast<void>(GetApplication().geometryJobManager().cancel(
                geometryJobId(executionId)));
        }
        else {
            static_cast<void>(GetApplication().preparedEditExecutor().abandon(executionId));
        }
    }
}

Document& DocumentCollaborationService::document() const noexcept
{
    return _document;
}

std::unique_lock<std::recursive_mutex> DocumentCollaborationService::lockCommitMutex() const
{
    return std::unique_lock<std::recursive_mutex>(_document.collaborationCommitMutex());
}

bool DocumentCollaborationService::runOnOwnerThread(const std::function<bool()>& fn)
{
    if (!fn) {
        throw std::invalid_argument("runOnOwnerThread requires a callable");
    }
    if (DocumentExecutionLane* lane = _document.executionLane();
        lane && !lane->isOwnerThread()) {
        DocumentWouldBlock::throwIfGuiThread(
            "DocumentCollaborationService::runOnOwnerThread()",
            "DocumentHandle::trySubmit() / async document APIs");
        return lane->dispatchToOwner(fn);
    }
    return fn();
}

int DocumentCollaborationService::openCompatibilityTransaction(
    TransactionName name,
    const int transactionId)
{
    return _coordinator.openCompatibilityTransaction(std::move(name), transactionId);
}

int DocumentCollaborationService::openMutationTransaction(
    std::string name,
    const int transactionId)
{
    return _coordinator.openMutationTransaction(std::move(name), transactionId);
}

int DocumentCollaborationService::setActiveCompatibilityTransaction(
    TransactionName name,
    const int transactionId)
{
    return _coordinator.setActiveCompatibilityTransaction(std::move(name), transactionId);
}

void DocumentCollaborationService::commitCompatibilityTransaction()
{
    _coordinator.commitCompatibilityTransaction();
}

void DocumentCollaborationService::abortCompatibilityTransaction()
{
    _coordinator.abortCompatibilityTransaction();
}

bool DocumentCollaborationService::undoCompatibilityTransaction(const int transactionId)
{
    return _coordinator.undoCompatibilityTransaction(transactionId);
}

bool DocumentCollaborationService::redoCompatibilityTransaction(const int transactionId)
{
    return _coordinator.redoCompatibilityTransaction(transactionId);
}

void DocumentCollaborationService::clearCompatibilityTransactionHistory()
{
    _coordinator.clearCompatibilityTransactionHistory();
}

bool DocumentCollaborationService::commitApplicationTransaction()
{
    return _coordinator.commitApplicationTransaction();
}

void DocumentCollaborationService::abortApplicationTransaction()
{
    _coordinator.abortApplicationTransaction();
}

EditSession DocumentCollaborationService::beginEditSession(std::string actorId)
{
    auto lifecyclePin = pinDocumentAccess();
    if (!lifecyclePin) {
        throw Base::RuntimeError("cannot begin an edit session while document is closing");
    }
    if (actorId.empty()) {
        throw std::invalid_argument("edit session actor identity is required");
    }
    DocumentIdentity identity;
    bool lifecyclePinned = false;
    {
        std::lock_guard lock(_document.collaborationCommitMutex());
        identity = _document.collaborationIdentity();
        if (identity.state != DocumentLifecycleState::Live) {
            throw Base::RuntimeError(
                "cannot begin an edit session for a non-live document");
        }
        _document.beginCollaborationStableReadCapture();
        lifecyclePinned = true;
    }
    BOOST_SCOPE_EXIT_ALL(&) {
        if (lifecyclePinned) {
            _document.finishCollaborationStableReadCapture();
        }
    };

    EditSession session(Base::Uuid::createUuid(), std::move(actorId), identity.instanceId);
    std::lock_guard lock(_sessionMutex);
    const auto [position, inserted] = _sessions.emplace(session.sessionId(), session);
    if (!inserted) {
        throw Base::RuntimeError("generated duplicate edit session identity");
    }
    return position->second;
}

std::optional<EditSession> DocumentCollaborationService::sessionStatus(
    const std::string& sessionId) const
{
    auto lifecyclePin = pinDocumentAccess();
    if (!lifecyclePin) {
        return std::nullopt;
    }
    {
        std::lock_guard lock(_document.collaborationCommitMutex());
        if (_document.collaborationIdentity().state != DocumentLifecycleState::Live
            || _document.collaborationNotificationsReplaying()) {
            return std::nullopt;
        }
    }
    return findSession(sessionId);
}

std::optional<EditSession> DocumentCollaborationService::findSession(const std::string& sessionId) const
{
    std::lock_guard lock(_sessionMutex);
    const auto found = _sessions.find(sessionId);
    if (found == _sessions.end()) {
        return std::nullopt;
    }
    return found->second;
}

std::size_t DocumentCollaborationService::activeEditSessionCount() const
{
    std::lock_guard lock(_sessionMutex);
    return static_cast<std::size_t>(std::count_if(
        _sessions.begin(),
        _sessions.end(),
        [](const auto& entry) {
            return entry.second.status() == EditSessionStatus::Active;
        }));
}

std::size_t DocumentCollaborationService::retainedEditSessionCount() const
{
    std::lock_guard lock(_sessionMutex);
    return _sessions.size();
}

bool DocumentCollaborationService::discardUnadoptedEditSession(const std::string& sessionId)
{
    if (sessionId.empty()) {
        return false;
    }
    // Pin the document for the erase. The session was never published, so
    // this does not take collaborationCommitMutex and cannot invert the
    // commit-mutex -> operation-mutex order used by submit().
    auto lifecyclePin = pinDocumentAccess();
    if (!lifecyclePin) {
        return false;
    }
    {
        // Same order as cancelAllForLifecycle: preparations, then sessions.
        // The locks are not held together.
        std::lock_guard preparations(_preparationMutex);
        for (const auto& [executionId, pending] : _pendingDetachedPreparations) {
            static_cast<void>(executionId);
            if (pending.sessionId == sessionId) {
                return false;
            }
        }
    }
    std::lock_guard sessions(_sessionMutex);
    return _sessions.erase(sessionId) != 0;
}

bool DocumentCollaborationService::cancelEdit(const std::string& sessionId, std::string reason)
{
    auto lifecyclePin = pinDocumentAccess();
    if (!lifecyclePin) {
        return false;
    }
    bool lifecyclePinned = false;
    {
        std::lock_guard lock(_document.collaborationCommitMutex());
        if (_document.collaborationIdentity().state != DocumentLifecycleState::Live
            || _document.collaborationNotificationsReplaying()) {
            return false;
        }
        _document.beginCollaborationStableReadCapture();
        lifecyclePinned = true;
    }
    BOOST_SCOPE_EXIT_ALL(&) {
        if (lifecyclePinned) {
            _document.finishCollaborationStableReadCapture();
        }
    };
    if (reason.empty()) {
        reason = "cancelled by caller";
    }
    {
        std::lock_guard lock(_sessionMutex);
        const auto found = _sessions.find(sessionId);
        if (found == _sessions.end()) {
            return false;
        }
        found->second._status = EditSessionStatus::Cancelled;
        found->second._cancellationReason = std::move(reason);
    }
    if (const auto hook = _postCancelSessionTestHook.load(std::memory_order_acquire)) {
        hook();
    }

    std::vector<PreparedEditExecutionId> preparationIds;
    {
        std::lock_guard lock(_preparationMutex);
        for (const auto& [executionId, pending] : _pendingDetachedPreparations) {
            if (pending.sessionId == sessionId) {
                preparationIds.push_back(executionId);
            }
        }
    }
    for (const auto executionId : preparationIds) {
        if (isGeometryExecution(executionId)) {
            static_cast<void>(GetApplication().geometryJobManager().cancel(
                geometryJobId(executionId)));
        }
        else {
            static_cast<void>(GetApplication().preparedEditExecutor().cancel(executionId));
        }
    }
    return true;
}

std::vector<PreparedEditExecutionId>
DocumentCollaborationService::cancelAllForLifecycle(std::string reason)
{
    if (reason.empty()) {
        reason = "cancelled by document lifecycle change";
    }

    std::vector<PreparedEditExecutionId> executionIds;
    {
        std::lock_guard lock(_preparationMutex);
        executionIds.reserve(_pendingDetachedPreparations.size());
        for (const auto& [executionId, pending] : _pendingDetachedPreparations) {
            static_cast<void>(pending);
            executionIds.push_back(executionId);
        }
    }

    {
        std::lock_guard lock(_sessionMutex);
        // Allocate every cancellation reason before changing the first
        // session, so an allocation failure cannot leave a partial lifecycle
        // cancellation behind.
        std::vector<std::string> cancellationReasons;
        cancellationReasons.reserve(_sessions.size());
        for (std::size_t index = 0; index < _sessions.size(); ++index) {
            cancellationReasons.push_back(reason);
        }
        std::size_t index = 0;
        for (auto& [sessionId, session] : _sessions) {
            static_cast<void>(sessionId);
            session._status = EditSessionStatus::Cancelled;
            session._cancellationReason = std::move(cancellationReasons[index++]);
        }
    }

    {
        std::lock_guard lock(_preparationMutex);
        _pendingDetachedPreparations.clear();
    }
    return executionIds;
}

void DocumentCollaborationService::abandonLifecyclePreparations(
    const std::vector<PreparedEditExecutionId>& executionIds) noexcept
{
    for (const auto executionId : executionIds) {
        if (isGeometryExecution(executionId)) {
            static_cast<void>(GetApplication().geometryJobManager().cancel(
                geometryJobId(executionId)));
        }
        else {
            static_cast<void>(GetApplication().preparedEditExecutor().abandon(executionId));
        }
    }
}

EditSession DocumentCollaborationService::requireActiveSession(
    const std::string& sessionId) const
{
    std::lock_guard lock(_sessionMutex);
    const auto found = _sessions.find(sessionId);
    if (found == _sessions.end()) {
        throw std::invalid_argument("unknown edit session");
    }
    if (found->second.status() != EditSessionStatus::Active) {
        throw Base::RuntimeError("edit session is cancelled");
    }
    return found->second;
}

CollaborationEditSnapshot DocumentCollaborationService::captureSemanticRevisions(
    std::vector<DocumentRevisionKey> keys) const
{
    auto lifecyclePin = pinDocumentAccess();
    if (!lifecyclePin) {
        throw Base::RuntimeError(
            "cannot capture semantic revisions while document is closing");
    }
    return DocumentCollaborationService::invokeCollaborationOnDocumentThread<CollaborationEditSnapshot>(
        _document,
        [this, keys = std::move(keys)]() mutable {
            return captureSemanticRevisionsOnDocumentThread(std::move(keys));
        });
}

CollaborationEditSnapshot DocumentCollaborationService::captureSemanticRevisionsOnDocumentThread(
    std::vector<DocumentRevisionKey> keys) const
{
    if (!_document.isCollaborationOwnerThread()) {
        throw Base::RuntimeError(
            "semantic revision capture was not dispatched to the document owner thread");
    }
    std::lock_guard lock(_document.collaborationCommitMutex());
    if (_document.collaborationStableReadBlocked()) {
        throw Base::RuntimeError(
            "semantic revision capture requires a stable document boundary");
    }
    _document.beginCollaborationStableReadCapture();
    BOOST_SCOPE_EXIT_ALL(&) {
        _document.finishCollaborationStableReadCapture();
    };
    const auto identity = _document.collaborationIdentity();
    if (identity.state != DocumentLifecycleState::Live) {
        throw Base::RuntimeError("cannot capture semantic revisions for a non-live document");
    }
    keys = canonicalKeys(std::move(keys));
    return {"", identity.instanceId, identity.lifecycleEpoch,
            _document.collaborationRevisions().capture(keys)};
}

CollaborationEditSnapshot DocumentCollaborationService::snapshotForEdit(
    const std::string& sessionId,
    std::vector<DocumentRevisionKey> keys) const
{
    auto lifecyclePin = pinDocumentAccess();
    if (!lifecyclePin) {
        throw Base::RuntimeError("cannot capture a collaboration snapshot while document is closing");
    }
    return DocumentCollaborationService::invokeCollaborationOnDocumentThread<CollaborationEditSnapshot>(
        _document,
        [this, sessionId, keys = std::move(keys)]() mutable {
            return snapshotForEditOnDocumentThread(sessionId, std::move(keys));
        });
}

CollaborationEditSnapshot DocumentCollaborationService::snapshotForEditOnDocumentThread(
    const std::string& sessionId,
    std::vector<DocumentRevisionKey> keys) const
{
    if (!_document.isCollaborationOwnerThread()) {
        throw Base::RuntimeError("collaboration snapshot was not dispatched to the document owner thread");
    }
    std::lock_guard lock(_document.collaborationCommitMutex());
    if (_document.collaborationStableReadBlocked()) {
        throw Base::RuntimeError(
            "collaboration snapshots require a stable document boundary");
    }
    _document.beginCollaborationStableReadCapture();
    BOOST_SCOPE_EXIT_ALL(&) {
        _document.finishCollaborationStableReadCapture();
    };
    const EditSession session = requireActiveSession(sessionId);
    const auto identity = _document.collaborationIdentity();
    if (identity.state != DocumentLifecycleState::Live
        || identity.instanceId != session.documentInstanceId()) {
        throw Base::RuntimeError("edit session targets a stale document instance");
    }
    keys = canonicalKeys(std::move(keys));
    return {session.sessionId(),
            identity.instanceId,
            identity.lifecycleEpoch,
            _document.collaborationRevisions().capture(keys)};
}

PreparedEdit DocumentCollaborationService::prepareEdit(
    const std::string& sessionId,
    std::string operationId,
    const CollaborativeOperationIntent& intent,
    std::string provenance)
{
    auto lifecyclePin = pinDocumentAccess();
    if (!lifecyclePin) {
        throw Base::RuntimeError("cannot prepare collaboration work while document is closing");
    }
    return DocumentCollaborationService::invokeCollaborationOnDocumentThread<PreparedEdit>(
        _document,
        [this,
         sessionId,
         operationId = std::move(operationId),
         &intent,
         provenance = std::move(provenance)]() mutable {
            return prepareEditOnDocumentThread(sessionId,
                                               std::move(operationId),
                                               intent,
                                               std::move(provenance),
                                               nullptr);
        });
}

PreparedEdit DocumentCollaborationService::prepareEditWithExpectedRevisions(
    const std::string& sessionId,
    std::string operationId,
    const CollaborativeOperationIntent& intent,
    std::vector<DocumentRevisionObservation> expectedRevisions,
    std::string provenance)
{
    auto lifecyclePin = pinDocumentAccess();
    if (!lifecyclePin) {
        throw Base::RuntimeError("cannot prepare collaboration work while document is closing");
    }
    return DocumentCollaborationService::invokeCollaborationOnDocumentThread<PreparedEdit>(
        _document,
        [this,
         sessionId,
         operationId = std::move(operationId),
         &intent,
         expectedRevisions = std::move(expectedRevisions),
         provenance = std::move(provenance)]() mutable {
            return prepareEditOnDocumentThread(sessionId,
                                               std::move(operationId),
                                               intent,
                                               std::move(provenance),
                                               &expectedRevisions);
        });
}

PreparedEdit DocumentCollaborationService::prepareEditOnDocumentThread(
    const std::string& sessionId,
    std::string operationId,
    const CollaborativeOperationIntent& intent,
    std::string provenance,
    const std::vector<DocumentRevisionObservation>* expectedRevisionFence)
{
    if (!_document.isCollaborationOwnerThread()) {
        throw Base::RuntimeError(
            "collaboration preparation was not dispatched to the document owner thread");
    }
    std::lock_guard lock(_document.collaborationCommitMutex());
    // Inline typed intent may be prepared while objects are merely touched.
    // The final DCC admission still rejects an eager commit until pending
    // recompute is resolved, and revisions protect a preparation from any
    // detached result committed in the meantime. Lifecycle, replay and
    // teardown boundaries remain excluded.
    //
    // Only a recompute may be prepared inside the caller's transaction: it
    // commits in a nested transaction of its own, so it neither observes nor
    // disturbs the caller's edits. Every other preparation still requires a
    // clean native state, which is what the asynchronous path opposite
    // decides the same way.
    const bool recomputeCapture =
        intent.operationType == GenericIsolatedRecomputeOperationType;
    if (recomputeCapture ? _document.collaborationNestedRecomputeCaptureBlocked()
                         : _document.collaborationRecomputeCaptureBlocked()) {
        throw Base::RuntimeError(
            "collaboration preparation requires a stable document boundary");
    }
    _document.beginCollaborationStableReadCapture();
    BOOST_SCOPE_EXIT_ALL(&) {
        _document.finishCollaborationStableReadCapture();
    };
    const EditSession session = requireActiveSession(sessionId);
    const auto identity = _document.collaborationIdentity();
    if (identity.state != DocumentLifecycleState::Live
        || identity.instanceId != session.documentInstanceId()) {
        throw Base::RuntimeError("edit session targets a stale document instance");
    }
    if (!_document.collaborationPreparationSupported()) {
        throw Base::RuntimeError(
            "document contains a mutable Python payload that cannot be prepared");
    }

    auto preparation =
        CollaborativeOperationRegistry::instance().prepare(_document, intent);
    if (preparation.isDetached()) {
        throw Base::RuntimeError(
            "operation requires detached preparation through the asynchronous executor");
    }
    std::vector<DocumentRevisionKey> dependencyUnion = preparation.readSet;
    dependencyUnion.insert(dependencyUnion.end(),
                           preparation.writeSet.begin(),
                           preparation.writeSet.end());
    std::sort(dependencyUnion.begin(),
              dependencyUnion.end(),
              [](const auto& left, const auto& right) { return left < right; });
    dependencyUnion.erase(std::unique(dependencyUnion.begin(), dependencyUnion.end()),
                          dependencyUnion.end());

    auto expected =
        captureExpectedForDependencies(_document, dependencyUnion, expectedRevisionFence);

    return PreparedEdit(PreparedEdit::ConstructionKey {},
                        preparation.registrationId,
                        std::move(operationId),
                        identity.instanceId,
                        identity.lifecycleEpoch,
                        intent.operationType,
                        std::move(expected),
                        std::move(preparation.readSet),
                        std::move(preparation.writeSet),
                        std::move(preparation.publicationEffects),
                        std::move(provenance),
                        std::move(preparation.operation));
}

PreparedEditExecutionId DocumentCollaborationService::prepareEditAsync(
    const std::string& sessionId,
    std::string operationId,
    const CollaborativeOperationIntent& intent,
    std::string provenance)
{
    return prepareEditAsync(sessionId,
                            std::move(operationId),
                            intent,
                            std::move(provenance),
                            {});
}

PreparedEditExecutionId DocumentCollaborationService::prepareEditAsync(
    const std::string& sessionId,
    std::string operationId,
    const CollaborativeOperationIntent& intent,
    std::string provenance,
    std::vector<DocumentRevisionObservation> expectedRevisions)
{
    auto lifecyclePin = pinDocumentAccess();
    if (!lifecyclePin) {
        throw Base::RuntimeError(
            "cannot prepare detached collaboration work while document is closing");
    }
    return DocumentCollaborationService::invokeCollaborationOnDocumentThread<PreparedEditExecutionId>(
        _document,
        [this,
         sessionId,
         operationId = std::move(operationId),
         intent,
         provenance = std::move(provenance),
         expectedRevisions = std::move(expectedRevisions)]() mutable {
            return prepareEditAsyncOnDocumentThread(sessionId,
                                                    std::move(operationId),
                                                    intent,
                                                    std::move(provenance),
                                                    &expectedRevisions);
        });
}

PreparedEditExecutionId DocumentCollaborationService::prepareEditAsyncOnDocumentThread(
    const std::string& sessionId,
    std::string operationId,
    const CollaborativeOperationIntent& intent,
    std::string provenance,
    const std::vector<DocumentRevisionObservation>* expectedRevisionFence)
{
    if (!_document.isCollaborationOwnerThread()) {
        throw Base::RuntimeError(
            "detached preparation was not dispatched to the document owner thread");
    }

    PendingDetachedPreparation pending;
    CollaborativeOperationPreparation::DetachedTask detachedTask;
    std::unique_ptr<CollaborativeOperationPreparation::IsolatedTask> isolatedTask;
    PreparationPolicy preparationPolicy {PreparationPolicy::Inline};
    bool lifecyclePinned = false;
    BOOST_SCOPE_EXIT_ALL(&) {
        if (lifecyclePinned) {
            _document.finishCollaborationStableReadCapture();
        }
    };
    {
        std::lock_guard lock(_document.collaborationCommitMutex());
        const bool recomputeCapture =
            intent.operationType == GenericIsolatedRecomputeOperationType;
        if (recomputeCapture ? _document.collaborationNestedRecomputeCaptureBlocked()
                             : _document.collaborationStableReadBlocked()) {
            throw Base::RuntimeError(
                "detached preparation requires a stable document boundary");
        }
        _document.beginCollaborationStableReadCapture();
        lifecyclePinned = true;
        const EditSession session = requireActiveSession(sessionId);
        const auto identity = _document.collaborationIdentity();
        if (identity.state != DocumentLifecycleState::Live
            || identity.instanceId != session.documentInstanceId()) {
            throw Base::RuntimeError("edit session targets a stale document instance");
        }
        if (!_document.collaborationPreparationSupported()
            && intent.operationType != GenericIsolatedRecomputeOperationType) {
            throw Base::RuntimeError(
                "document contains a mutable Python payload that cannot be prepared off-thread");
        }

        auto preparation =
            CollaborativeOperationRegistry::instance().prepare(_document, intent);
        if (!preparation.isDetached()) {
            throw Base::RuntimeError(
                "operation does not provide detached preparation");
        }
        if (preparation.policy != PreparationPolicy::DetachedInProcess
            && preparation.policy != PreparationPolicy::IsolatedProcess) {
            throw Base::RuntimeError(
                "detached preparation returned an invalid execution policy");
        }
        if (preparation.policy == PreparationPolicy::IsolatedProcess
            && !preparation.isolatedTask) {
            throw Base::RuntimeError(
                "isolated geometry preparation requires a GeometryJobManager adapter");
        }

        std::vector<DocumentRevisionKey> dependencyUnion = preparation.readSet;
        dependencyUnion.insert(dependencyUnion.end(),
                               preparation.writeSet.begin(),
                               preparation.writeSet.end());
        std::sort(dependencyUnion.begin(),
                  dependencyUnion.end(),
                  [](const auto& left, const auto& right) { return left < right; });
        dependencyUnion.erase(
            std::unique(dependencyUnion.begin(), dependencyUnion.end()),
            dependencyUnion.end());

        pending.sessionId = sessionId;
        pending.adapterRegistrationId = preparation.registrationId;
        pending.operationId = std::move(operationId);
        pending.documentInstanceId = identity.instanceId;
        pending.lifecycleEpoch = identity.lifecycleEpoch;
        pending.operationType = intent.operationType;
        pending.expectedRevisions =
            captureExpectedForDependencies(_document, dependencyUnion, expectedRevisionFence);
        pending.readSet = std::move(preparation.readSet);
        pending.writeSet = std::move(preparation.writeSet);
        pending.publicationEffects = std::move(preparation.publicationEffects);
        pending.provenance = std::move(provenance);
        if (pending.adapterRegistrationId == 0) {
            throw std::invalid_argument(
                "detached preparation adapter registration must be nonzero");
        }
        auto canonical = validatePreparedEditMetadata(
            pending.operationId,
            pending.documentInstanceId,
            pending.lifecycleEpoch,
            pending.operationType,
            std::move(pending.expectedRevisions),
            std::move(pending.readSet),
            std::move(pending.writeSet),
            std::move(pending.publicationEffects),
            pending.provenance);
        pending.expectedRevisions = std::move(canonical.expectedRevisions);
        pending.readSet = std::move(canonical.readSet);
        pending.writeSet = std::move(canonical.writeSet);
        pending.publicationEffects = std::move(canonical.publicationEffects);
        detachedTask = std::move(preparation.detachedTask);
        isolatedTask = std::move(preparation.isolatedTask);
        preparationPolicy = preparation.policy;
        if (isolatedTask) {
            pending.backend = PendingDetachedPreparation::Backend::IsolatedProcess;
            pending.isolatedResultDecoder = isolatedTask->decodeResult;
            pending.isolatedPublicationEffectDecoder =
                isolatedTask->decodePublicationEffects;
        }
    }

    // Never acquire either execution queue while the document commit mutex is held.
    PreparedEditExecutionId executionId = 0;
    if (isolatedTask) {
        const auto jobId = GetApplication().geometryJobManager().submit(
            std::move(isolatedTask->request),
            std::move(isolatedTask->inputArchive));
        executionId = publicGeometryExecutionId(jobId);
    }
    else {
        executionId = GetApplication().preparedEditExecutor().submit(
            std::move(detachedTask), preparationPolicy);
    }
    if (const auto hook = _postSubmitTestHook.load(std::memory_order_acquire)) {
        hook();
    }
    try {
        std::lock_guard lock(_preparationMutex);
        const auto [position, inserted] =
            _pendingDetachedPreparations.emplace(executionId, std::move(pending));
        if (!inserted) {
            throw Base::RuntimeError("duplicate detached preparation identity");
        }
    }
    catch (...) {
        if (isGeometryExecution(executionId)) {
            static_cast<void>(GetApplication().geometryJobManager().cancel(
                geometryJobId(executionId)));
        }
        else {
            static_cast<void>(GetApplication().preparedEditExecutor().abandon(executionId));
        }
        throw;
    }

    const auto currentSession = sessionStatus(sessionId);
    if (!currentSession || currentSession->status() != EditSessionStatus::Active) {
        if (isGeometryExecution(executionId)) {
            static_cast<void>(GetApplication().geometryJobManager().cancel(
                geometryJobId(executionId)));
        }
        else {
            static_cast<void>(GetApplication().preparedEditExecutor().cancel(executionId));
        }
    }
    return executionId;
}

std::optional<PreparedEditExecutionSnapshot>
DocumentCollaborationService::preparedEditStatus(
    const PreparedEditExecutionId executionId) const
{
    auto lifecyclePin = pinDocumentAccess();
    if (!lifecyclePin) {
        return std::nullopt;
    }
    {
        std::lock_guard lock(_document.collaborationCommitMutex());
        if (_document.collaborationIdentity().state != DocumentLifecycleState::Live
            || _document.collaborationNotificationsReplaying()) {
            return std::nullopt;
        }
    }
    {
        std::lock_guard lock(_preparationMutex);
        if (!_pendingDetachedPreparations.contains(executionId)) {
            return std::nullopt;
        }
    }
    if (!isGeometryExecution(executionId)) {
        return GetApplication().preparedEditExecutor().status(executionId);
    }
    const auto geometryStatus = GetApplication().geometryJobManager().status(
        geometryJobId(executionId));
    if (!geometryStatus) {
        return std::nullopt;
    }
    return PreparedEditExecutionSnapshot {executionId,
                                          preparationStatus(geometryStatus->state),
                                          geometryStatus->diagnostic};
}

bool DocumentCollaborationService::cancelPreparedEdit(
    const PreparedEditExecutionId executionId)
{
    auto lifecyclePin = pinDocumentAccess();
    if (!lifecyclePin) {
        return false;
    }
    bool lifecyclePinned = false;
    {
        std::lock_guard lock(_document.collaborationCommitMutex());
        if (_document.collaborationIdentity().state != DocumentLifecycleState::Live
            || _document.collaborationNotificationsReplaying()) {
            return false;
        }
        _document.beginCollaborationStableReadCapture();
        lifecyclePinned = true;
    }
    BOOST_SCOPE_EXIT_ALL(&) {
        if (lifecyclePinned) {
            _document.finishCollaborationStableReadCapture();
        }
    };
    {
        std::lock_guard lock(_preparationMutex);
        if (!_pendingDetachedPreparations.contains(executionId)) {
            return false;
        }
    }
    if (isGeometryExecution(executionId)) {
        return GetApplication().geometryJobManager().cancel(geometryJobId(executionId));
    }
    return GetApplication().preparedEditExecutor().cancel(executionId);
}

std::optional<CollaborationPreparedEditResult>
DocumentCollaborationService::takePreparedEdit(
    const std::string& sessionId,
    const PreparedEditExecutionId executionId)
{
    auto lifecyclePin = pinDocumentAccess();
    if (!lifecyclePin) {
        return std::nullopt;
    }
    return DocumentCollaborationService::invokeCollaborationOnDocumentThread<std::optional<CollaborationPreparedEditResult>>(
        _document,
        [this, sessionId, executionId] {
            return takePreparedEditOnDocumentThread(sessionId, executionId);
        });
}

std::optional<CollaborationPreparedEditResult>
DocumentCollaborationService::takeRecomputePreparedEdit(
    const std::string& sessionId,
    const PreparedEditExecutionId executionId)
{
    auto lifecyclePin = pinDocumentAccess();
    if (!lifecyclePin) {
        return std::nullopt;
    }
    return DocumentCollaborationService::invokeCollaborationOnDocumentThread<std::optional<CollaborationPreparedEditResult>>(
        _document,
        [this, sessionId, executionId] {
            return takePreparedEditOnDocumentThread(sessionId, executionId, true);
        });
}

std::optional<CollaborationPreparedEditResult>
DocumentCollaborationService::takePreparedEditOnDocumentThread(
    const std::string& sessionId,
    const PreparedEditExecutionId executionId,
    const bool allowPendingRecompute)
{
    if (!_document.isCollaborationOwnerThread()) {
        throw Base::RuntimeError(
            "detached result collection was not dispatched to the document owner thread");
    }

    bool lifecyclePinned = false;
    {
        std::lock_guard lock(_document.collaborationCommitMutex());
        const auto identity = _document.collaborationIdentity();
        // A recompute prepares under the nested predicate, so it has to be
        // collected under the same one: the caller's own undo transaction is
        // not a foreign mutation boundary. Refusing here left the result
        // uncollectable and failed the feature with "terminal detached
        // preparation could not be collected", which is what made a
        // recompute inside a transaction fail instead of apply.
        const bool captureBlocked = allowPendingRecompute
            ? _document.collaborationNestedRecomputeCaptureBlocked()
            : _document.collaborationStableReadBlocked();
        if (identity.state != DocumentLifecycleState::Live || captureBlocked) {
            return std::nullopt;
        }
        _document.beginCollaborationStableReadCapture();
        lifecyclePinned = true;
    }
    BOOST_SCOPE_EXIT_ALL(&) {
        if (lifecyclePinned) {
            _document.finishCollaborationStableReadCapture();
        }
    };

    PendingDetachedPreparation pending;
    std::optional<PreparedEditExecutionResult> terminal;
    std::optional<GeometryJobResult> geometryTerminal;
    {
        std::lock_guard lock(_preparationMutex);
        const auto found = _pendingDetachedPreparations.find(executionId);
        if (found == _pendingDetachedPreparations.end()) {
            return std::nullopt;
        }
        if (found->second.sessionId != sessionId) {
            throw std::invalid_argument(
                "detached preparation belongs to a different edit session");
        }
        if (found->second.collecting) {
            return std::nullopt;
        }
        found->second.collecting = true;
    }

    // Execution-queue locks and the document-service mutex must never be nested.
    if (isGeometryExecution(executionId)) {
        geometryTerminal = GetApplication().geometryJobManager().takeResult(
            geometryJobId(executionId));
    }
    else {
        terminal = GetApplication().preparedEditExecutor().takeResult(executionId);
    }
    if (const auto hook = _postTakeResultTestHook.load(std::memory_order_acquire)) {
        hook();
    }
    {
        std::lock_guard lock(_preparationMutex);
        const auto found = _pendingDetachedPreparations.find(executionId);
        if (found == _pendingDetachedPreparations.end()) {
            return std::nullopt;
        }
        if (!terminal && !geometryTerminal) {
            found->second.collecting = false;
            return std::nullopt;
        }
        pending = std::move(found->second);
        _pendingDetachedPreparations.erase(found);
    }

    if (geometryTerminal) {
        terminal.emplace();
        terminal->id = executionId;
        terminal->status = preparationStatus(geometryTerminal->state);
        terminal->diagnostic = geometryTerminal->diagnostic;
        if (terminal->status == PreparedEditExecutionStatus::Completed) {
            try {
                if (pending.backend
                        != PendingDetachedPreparation::Backend::IsolatedProcess
                    || !pending.isolatedResultDecoder) {
                    throw std::runtime_error(
                        "isolated geometry result has no trusted parent decoder");
                }
                GeometryArchiveExpectation expectation;
                expectation.kind = GeometryArchiveKind::Result;
                expectation.jobId = geometryTerminal->id;
                expectation.operationType = geometryTerminal->operationType;
                expectation.buildFingerprint = geometryTerminal->buildFingerprint;
                expectation.inputDigest = geometryTerminal->inputDigest;
                auto decoded = GeometryArchiveCodec::readValidated(
                    geometryTerminal->resultArtifact, expectation);
                if (!decoded.success()) {
                    throw std::runtime_error(decoded.error.code + ": "
                                             + decoded.error.message);
                }
                if (decoded.archive->archiveDigest != geometryTerminal->resultDigest) {
                    throw std::runtime_error(
                        "isolated geometry result publication digest mismatch");
                }
                terminal->operation = pending.isolatedResultDecoder(*decoded.archive);
                if (pending.isolatedPublicationEffectDecoder) {
                    auto refinedEffects =
                        pending.isolatedPublicationEffectDecoder(*decoded.archive);
                    std::unordered_set<DocumentRevisionKey, DocumentRevisionKeyHash>
                        authorizedWrites(pending.writeSet.begin(), pending.writeSet.end());
                    std::unordered_set<DocumentRevisionKey, DocumentRevisionKeyHash>
                        refinedWrites;
                    for (const auto& effect : refinedEffects) {
                        if (!effect.key.valid() || effect.revisionDelta == 0
                            || !authorizedWrites.contains(effect.key)
                            || !refinedWrites.insert(effect.key).second) {
                            throw std::runtime_error(
                                "trusted isolated result effects exceed the prepared write authority");
                        }
                    }
                    std::vector<DocumentRevisionKey> refinedWriteSet;
                    refinedWriteSet.reserve(refinedWrites.size());
                    for (const auto& key : pending.writeSet) {
                        if (refinedWrites.contains(key)) {
                            refinedWriteSet.push_back(key);
                        }
                    }
                    pending.writeSet = std::move(refinedWriteSet);
                    pending.publicationEffects = std::move(refinedEffects);
                }
            }
            catch (const std::exception& error) {
                terminal->status = PreparedEditExecutionStatus::Failed;
                terminal->diagnostic =
                    std::string("isolated geometry result rejected: ") + error.what();
            }
            catch (...) {
                terminal->status = PreparedEditExecutionStatus::Failed;
                terminal->diagnostic =
                    "isolated geometry result rejected with an unknown exception";
            }
        }
    }

    CollaborationPreparedEditResult result;
    result.executionId = executionId;
    result.status = terminal->status;
    result.diagnostic = std::move(terminal->diagnostic);
    if (terminal->status != PreparedEditExecutionStatus::Completed) {
        return result;
    }

    std::lock_guard lock(_document.collaborationCommitMutex());
    const auto session = sessionStatus(sessionId);
    if (!session || session->status() != EditSessionStatus::Active) {
        result.status = PreparedEditExecutionStatus::Cancelled;
        result.diagnostic = session
            ? session->cancellationReason().value_or("edit session is cancelled")
            : "edit session no longer exists";
        return result;
    }
    const auto identity = _document.collaborationIdentity();
    if (identity.state != DocumentLifecycleState::Live
        || identity.instanceId != pending.documentInstanceId
        || identity.lifecycleEpoch != pending.lifecycleEpoch
        || session->documentInstanceId() != pending.documentInstanceId) {
        result.status = PreparedEditExecutionStatus::Failed;
        result.diagnostic = "detached preparation targets a stale document instance";
        return result;
    }
    if (!CollaborativeOperationRegistry::instance().matches(
            pending.adapterRegistrationId, pending.operationType)) {
        result.status = PreparedEditExecutionStatus::Failed;
        result.diagnostic = "detached adapter registration is no longer trusted";
        return result;
    }
    if (!terminal->operation
        || terminal->operation->typeId() != pending.operationType) {
        result.status = PreparedEditExecutionStatus::Failed;
        result.diagnostic = "detached task returned a mismatched operation type";
        return result;
    }

    try {
        result.preparedEdit.reset(new PreparedEdit(
            PreparedEdit::ConstructionKey {},
            pending.adapterRegistrationId,
            std::move(pending.operationId),
            pending.documentInstanceId,
            pending.lifecycleEpoch,
            std::move(pending.operationType),
            std::move(pending.expectedRevisions),
            std::move(pending.readSet),
            std::move(pending.writeSet),
            std::move(pending.publicationEffects),
            std::move(pending.provenance),
            std::move(terminal->operation)));
    }
    catch (const std::exception& error) {
        result.status = PreparedEditExecutionStatus::Failed;
        result.diagnostic =
            std::string("detached prepared edit validation failed: ") + error.what();
    }
    return result;
}

DocumentCommitResult DocumentCollaborationService::commitEdit(const std::string& sessionId,
                                                               const PreparedEdit& edit)
{
    auto lifecyclePin = pinDocumentAccess();
    if (!lifecyclePin) {
        return rejectedCommit(DocumentCommitStatus::StaleDocument,
                              edit,
                              "document close has sealed collaboration access");
    }
    if (auto rejected = rejectSerializedCompatibilityDispatch(edit.operationId())) {
        return std::move(*rejected);
    }
    if (setterBlocksSynchronousCommit(_document)) {
        return rejectedCommit(DocumentCommitStatus::Busy,
                              edit,
                              "a property setter on this thread prevents synchronous commit");
    }
    // Always hop through the document owner (lane / MainThreadSignal). A headless
    // short-circuit to _coordinator.commit would skip session cancel / stale checks
    // in commitEditOnDocumentThread and let a queued cancel lose the race.
    return DocumentCollaborationService::invokeCollaborationOnDocumentThread<DocumentCommitResult>(
        _document,
        [this, sessionId, &edit] { return commitEditOnDocumentThread(sessionId, edit); });
}

DocumentCommitResult DocumentCollaborationService::commitEditOnDocumentThread(
    const std::string& sessionId,
    const PreparedEdit& edit)
{
    if (!_document.isCollaborationOwnerThread()) {
        return rejectedCommit(DocumentCommitStatus::Unsupported,
                              edit,
                              "collaboration commit was not dispatched to the document owner thread");
    }
    for (;;) {
        std::unique_lock lock(_document.collaborationCommitMutex());
        if (_document.collaborationNotificationsReplaying()) {
            return rejectedCommit(DocumentCommitStatus::Busy,
                                  edit,
                                  "a committed collaboration boundary is notifying observers");
        }
        const auto identity = _document.collaborationIdentity();
        if (identity.state != DocumentLifecycleState::Live
            || identity.instanceId != edit.documentInstanceId()
            || identity.lifecycleEpoch != edit.lifecycleEpoch()) {
            return rejectedCommit(DocumentCommitStatus::StaleDocument,
                                  edit,
                                  "prepared edit targets a stale document lifecycle epoch");
        }
        const auto session = findSession(sessionId);
        if (!session) {
            return rejectedCommit(DocumentCommitStatus::InvalidPreparedEdit,
                                  edit,
                                  "unknown edit session");
        }
        if (session->documentInstanceId() != edit.documentInstanceId()) {
            return rejectedCommit(DocumentCommitStatus::StaleDocument,
                                  edit,
                                  "edit session and prepared edit target different documents");
        }
        if (session->status() != EditSessionStatus::Active) {
            return rejectedCommit(DocumentCommitStatus::Cancelled,
                                  edit,
                                  session->cancellationReason().value_or("edit session is cancelled"));
        }
        if (!CollaborativeOperationRegistry::instance().matches(
                edit.adapterRegistrationId(), edit.operationType())) {
            return rejectedCommit(DocumentCommitStatus::InvalidPreparedEdit,
                                  edit,
                                  "prepared edit adapter registration is no longer trusted");
        }
        auto result = preserveSerializedCallbackAdmission(_coordinator.commit(edit));
        if (!result.presentationAdmissionDeferred) {
            return result;
        }
        // Only the typed pre-apply admission refusal can resume this same
        // payload. Release every service lock before waiting for the GUI,
        // then repeat lifecycle, session and adapter validation on wakeup.
        lock.unlock();
        if (!waitForLivePresentationRefresh()) {
            return result;
        }
    }
}

DocumentCommitResult DocumentCollaborationService::commitRecomputeEdit(
    const std::string& sessionId,
    const PreparedEdit& edit)
{
    auto lifecyclePin = pinDocumentAccess();
    if (!lifecyclePin) {
        return rejectedCommit(DocumentCommitStatus::StaleDocument,
                              edit,
                              "document close has sealed collaboration access");
    }
    if (auto rejected = rejectSerializedCompatibilityDispatch(edit.operationId())) {
        return std::move(*rejected);
    }
    if (setterBlocksSynchronousCommit(_document)) {
        return rejectedCommit(DocumentCommitStatus::Busy,
                              edit,
                              "a property setter on this thread prevents synchronous commit");
    }
    return DocumentCollaborationService::invokeCollaborationOnDocumentThread<DocumentCommitResult>(
        _document,
        [this, sessionId, &edit] { return commitRecomputeEditOnDocumentThread(sessionId, edit); });
}

DocumentCommitResult DocumentCollaborationService::commitRecomputeEditOnDocumentThread(
    const std::string& sessionId,
    const PreparedEdit& edit)
{
    if (!_document.isCollaborationOwnerThread()) {
        return rejectedCommit(DocumentCommitStatus::Unsupported,
                              edit,
                              "derived recompute commit was not dispatched to the document owner thread");
    }
    std::lock_guard lock(_document.collaborationCommitMutex());
    if (_document.collaborationNotificationsReplaying()) {
        return rejectedCommit(DocumentCommitStatus::Busy,
                              edit,
                              "a committed collaboration boundary is notifying observers");
    }
    const auto identity = _document.collaborationIdentity();
    if (identity.state != DocumentLifecycleState::Live
        || identity.instanceId != edit.documentInstanceId()
        || identity.lifecycleEpoch != edit.lifecycleEpoch()) {
        return rejectedCommit(DocumentCommitStatus::StaleDocument,
                              edit,
                              "prepared recompute targets a stale document lifecycle epoch");
    }
    const auto session = findSession(sessionId);
    if (!session) {
        return rejectedCommit(DocumentCommitStatus::InvalidPreparedEdit,
                              edit,
                              "unknown recompute edit session");
    }
    if (session->documentInstanceId() != edit.documentInstanceId()) {
        return rejectedCommit(DocumentCommitStatus::StaleDocument,
                              edit,
                              "recompute session and prepared edit target different documents");
    }
    if (session->status() != EditSessionStatus::Active) {
        return rejectedCommit(DocumentCommitStatus::Cancelled,
                              edit,
                              session->cancellationReason().value_or(
                                  "recompute edit session is cancelled"));
    }
    if (!CollaborativeOperationRegistry::instance().matches(
            edit.adapterRegistrationId(), edit.operationType())) {
        return rejectedCommit(DocumentCommitStatus::InvalidPreparedEdit,
                              edit,
                              "prepared recompute adapter registration is no longer trusted");
    }
    return preserveSerializedCallbackAdmission(_coordinator.commitRecompute(edit));
}

DocumentCommitResult DocumentCollaborationService::commitCompatibilityMutation(
    CollaborationCompatibilityMutation mutation,
    CollaborationCompatibilityCallback callback)
{
    return commitCompatibilityMutationWithOptions(
        std::move(mutation), std::move(callback), {});
}

DocumentCommitResult
DocumentCollaborationService::commitCompatibilityMutationWithPostcondition(
    CollaborationCompatibilityMutation mutation,
    CollaborationCompatibilityCallback callback,
    CollaborationCompatibilityPostcondition postcondition)
{
    CollaborationCompatibilityMutationOptions options;
    options.postcondition = std::move(postcondition);
    return commitCompatibilityMutationWithOptions(
        std::move(mutation), std::move(callback), std::move(options));
}

DocumentCommitResult DocumentCollaborationService::commitCompatibilityMutationWithPolicy(
    CollaborationCompatibilityMutation mutation,
    CollaborationCompatibilityCallback callback,
    const CollaborationCompatibilityRecomputePolicy recomputePolicy)
{
    CollaborationCompatibilityMutationOptions options;
    options.recomputePolicy = recomputePolicy;
    return commitCompatibilityMutationWithOptions(
        std::move(mutation), std::move(callback), std::move(options));
}

DocumentCommitResult DocumentCollaborationService::commitCompatibilityMutationWithOptions(
    CollaborationCompatibilityMutation mutation,
    CollaborationCompatibilityCallback callback,
    CollaborationCompatibilityMutationOptions options)
{
    const std::string rejectedOperationId = "legacy-compatibility";
    auto lifecyclePin = pinDocumentAccess();
    if (!lifecyclePin) {
        return rejectedCompatibilityCommit(
            DocumentCommitStatus::StaleDocument,
            rejectedOperationId,
            "document close has sealed compatibility mutation access");
    }
    if (auto rejected = rejectSerializedCompatibilityDispatch(rejectedOperationId)) {
        return std::move(*rejected);
    }
    if (setterBlocksSynchronousCommit(_document)) {
        return rejectedCompatibilityCommit(
            DocumentCommitStatus::Busy,
            rejectedOperationId,
            "a property setter on this thread prevents synchronous commit");
    }
    return DocumentCollaborationService::invokeCollaborationOnDocumentThread<DocumentCommitResult>(
        _document,
        [this,
         mutation = std::move(mutation),
         callback = std::move(callback),
         options = std::move(options)]() mutable {
            return commitCompatibilityMutationWithOptionsOnDocumentThread(
                std::move(mutation), std::move(callback), std::move(options));
        });
}

DocumentCommitResult
DocumentCollaborationService::commitCompatibilityMutationOnDocumentThread(
    CollaborationCompatibilityMutation mutation,
    CollaborationCompatibilityCallback callback)
{
    return commitCompatibilityMutationWithOptionsOnDocumentThread(
        std::move(mutation), std::move(callback), {});
}

DocumentCommitResult
DocumentCollaborationService::commitCompatibilityMutationWithPostconditionOnDocumentThread(
    CollaborationCompatibilityMutation mutation,
    CollaborationCompatibilityCallback callback,
    CollaborationCompatibilityPostcondition postcondition)
{
    CollaborationCompatibilityMutationOptions options;
    options.postcondition = std::move(postcondition);
    return commitCompatibilityMutationWithOptionsOnDocumentThread(
        std::move(mutation), std::move(callback), std::move(options));
}

DocumentCommitResult
DocumentCollaborationService::commitCompatibilityMutationWithPolicyOnDocumentThread(
    CollaborationCompatibilityMutation mutation,
    CollaborationCompatibilityCallback callback,
    const CollaborationCompatibilityRecomputePolicy recomputePolicy)
{
    CollaborationCompatibilityMutationOptions options;
    options.recomputePolicy = recomputePolicy;
    return commitCompatibilityMutationWithOptionsOnDocumentThread(
        std::move(mutation), std::move(callback), std::move(options));
}

DocumentCommitResult
DocumentCollaborationService::commitCompatibilityMutationWithOptionsOnDocumentThread(
    CollaborationCompatibilityMutation mutation,
    CollaborationCompatibilityCallback callback,
    CollaborationCompatibilityMutationOptions options)
{
    const std::string rejectedOperationId = "legacy-compatibility";
    if (!_document.isCollaborationOwnerThread()) {
        return rejectedCompatibilityCommit(
            DocumentCommitStatus::Unsupported,
            rejectedOperationId,
            "compatibility mutation was not dispatched to the document owner thread");
    }
    if (!callback) {
        return rejectedCompatibilityCommit(DocumentCommitStatus::InvalidPreparedEdit,
                                           rejectedOperationId,
                                           "compatibility mutation callback is required");
    }

    std::unique_lock lock(_document.collaborationCommitMutex());
    const auto identity = _document.collaborationIdentity();
    if (identity.state != DocumentLifecycleState::Live) {
        return rejectedCompatibilityCommit(DocumentCommitStatus::StaleDocument,
                                           rejectedOperationId,
                                           "compatibility mutation targets a non-live document");
    }

    std::vector<DocumentRevisionPublicationRequest> effects {
        {DocumentRevisionKey::unknownModelMutation(), std::nullopt},
    };
    switch (mutation.scope) {
        case CollaborationCompatibilityScope::ObjectModel: {
            if (mutation.objectName.empty() || mutation.stableObjectIdentity.empty()) {
                return rejectedCompatibilityCommit(
                    DocumentCommitStatus::InvalidPreparedEdit,
                    rejectedOperationId,
                    "object compatibility mutation requires name and stable identity");
            }
            const auto* object = _document.getObject(mutation.objectName.c_str());
            if (!object
                || _document.collaborationObjectIdentity(*object)
                    != mutation.stableObjectIdentity) {
                return rejectedCompatibilityCommit(
                    DocumentCommitStatus::StaleDocument,
                    rejectedOperationId,
                    "object compatibility mutation targets a stale object identity");
            }
            effects.push_back({DocumentRevisionKey::objectModel(mutation.objectName),
                               mutation.stableObjectIdentity});
            if (!mutation.propertyName.empty()) {
                effects.push_back(
                    {DocumentRevisionKey::objectProperty(mutation.objectName,
                                                        mutation.propertyName),
                     mutation.stableObjectIdentity});
            }
            break;
        }
        case CollaborationCompatibilityScope::UnknownModel:
            if (!mutation.objectName.empty() || !mutation.stableObjectIdentity.empty()) {
                return rejectedCompatibilityCommit(
                    DocumentCommitStatus::InvalidPreparedEdit,
                    rejectedOperationId,
                    "unknown compatibility mutation cannot declare object scope");
            }
            break;
        case CollaborationCompatibilityScope::Structural:
            if (!mutation.objectName.empty() || !mutation.stableObjectIdentity.empty()) {
                return rejectedCompatibilityCommit(
                    DocumentCommitStatus::InvalidPreparedEdit,
                    rejectedOperationId,
                    "structural compatibility mutation cannot declare object scope");
            }
            break;
        default:
            return rejectedCompatibilityCommit(DocumentCommitStatus::InvalidPreparedEdit,
                                               rejectedOperationId,
                                               "unknown compatibility mutation scope");
    }

    std::sort(effects.begin(), effects.end(), [](const auto& left, const auto& right) {
        return left.key < right.key;
    });
    std::vector<DocumentRevisionKey> writeSet;
    writeSet.reserve(effects.size());
    for (const auto& effect : effects) {
        writeSet.push_back(effect.key);
    }
    // Compatibility revisions are ephemeral: acquire presentation admission
    // before capture, then transfer it to the coordinator for normal release
    // before deferred observers. Ordinary prepared edits retain their fences.
    std::unique_ptr<CollaborationPreparedMutationTargetScope> mutationTarget;
    for (;;) {
        if (auto rejected = _coordinator.rejectCommitPrerequisites(
                identity.instanceId,
                identity.lifecycleEpoch,
                rejectedOperationId,
                /*requireDetachedPreparationSupport=*/false,
                /*nestInCallerTransaction=*/false
            )) {
            return std::move(*rejected);
        }
        // Capture semantic revisions only after eager compatibility has settled any
        // preexisting mustExecute work. Otherwise settlement recompute publishes
        // before reservation and the stale expected set becomes Conflict.
        if (options.recomputePolicy == CollaborationCompatibilityRecomputePolicy::Eager
            && _document.mustExecute()) {
            try {
                // Settlement can defer a feature commit until an idle GUI refresh
                // finishes. That refresh may itself need this mutex and the GIL.
                lock.unlock();
                {
                    std::optional<Base::PyGILStateRelease> release;
                    if (Py_IsInitialized() && PyGILState_Check()) {
                        release.emplace();
                    }
                    bool recomputeError = false;
                    for (int pass = 0; pass < 2 && _document.mustExecute(); ++pass) {
                        static_cast<void>(_document.recompute({}, pass > 0, &recomputeError));
                    }
                }
                lock.lock();
            }
            catch (const Base::Exception& exception) {
                return rejectedCompatibilityCommit(
                    DocumentCommitStatus::Busy,
                    rejectedOperationId,
                    std::string("compatibility mutation could not settle pending recompute work: ")
                        + exception.what()
                );
            }
            catch (const std::exception& exception) {
                return rejectedCompatibilityCommit(
                    DocumentCommitStatus::Busy,
                    rejectedOperationId,
                    std::string("compatibility mutation could not settle pending recompute work: ")
                        + exception.what()
                );
            }
            const auto settledIdentity = _document.collaborationIdentity();
            if (settledIdentity.state != DocumentLifecycleState::Live
                || settledIdentity.instanceId != identity.instanceId
                || settledIdentity.lifecycleEpoch != identity.lifecycleEpoch) {
                return rejectedCompatibilityCommit(
                    DocumentCommitStatus::StaleDocument,
                    rejectedOperationId,
                    "compatibility mutation document changed during recompute settlement"
                );
            }
            if (mutation.scope == CollaborationCompatibilityScope::ObjectModel) {
                const auto* object = _document.getObject(mutation.objectName.c_str());
                if (!object
                    || _document.collaborationObjectIdentity(*object)
                        != mutation.stableObjectIdentity) {
                    return rejectedCompatibilityCommit(
                        DocumentCommitStatus::StaleDocument,
                        rejectedOperationId,
                        "compatibility mutation object changed during recompute settlement"
                    );
                }
            }
            if (_document.mustExecute()
                && !Internal::pendingRecomputeMatchesNativeErrors(
                    _document,
                    Internal::captureNativeRecomputeErrors(_document)
                )) {
                return rejectedCompatibilityCommit(
                    DocumentCommitStatus::Busy,
                    rejectedOperationId,
                    "document has pending recompute work outside the prepared operation"
                );
            }
        }
        // Settlement releases the commit mutex and can itself wait for a refresh.
        if (auto rejected = _coordinator.rejectCommitPrerequisites(
                identity.instanceId,
                identity.lifecycleEpoch,
                rejectedOperationId,
                /*requireDetachedPreparationSupport=*/false,
                /*nestInCallerTransaction=*/false
            )) {
            return std::move(*rejected);
        }
        try {
            mutationTarget = _coordinator.acquireCompatibilityMutationTarget();
            break;
        }
        catch (const LivePresentationRefreshInProgress& exception) {
            auto result = rejectedCompatibilityCommit(
                DocumentCommitStatus::Busy,
                rejectedOperationId,
                exception.what()
            );
            result.presentationAdmissionDeferred = exception.deferrable();
            result = preserveSerializedCallbackAdmission(std::move(result));
            if (!result.presentationAdmissionDeferred) {
                return result;
            }
            lock.unlock();
            if (const auto hook
                = _coordinator._preCompatibilityWaitTestHook.load(std::memory_order_acquire)) {
                hook();
            }
            if (!waitForLivePresentationRefresh()) {
                return result;
            }
            lock.lock();
        }
        catch (const Base::Exception& exception) {
            return rejectedCompatibilityCommit(
                DocumentCommitStatus::Busy,
                rejectedOperationId,
                exception.what()
            );
        }
        catch (const std::exception& exception) {
            return rejectedCompatibilityCommit(
                DocumentCommitStatus::Busy,
                rejectedOperationId,
                exception.what()
            );
        }
    }
    if (mutation.scope == CollaborationCompatibilityScope::ObjectModel) {
        const auto* object = _document.getObject(mutation.objectName.c_str());
        if (!object
            || _document.collaborationObjectIdentity(*object) != mutation.stableObjectIdentity) {
            return rejectedCompatibilityCommit(
                DocumentCommitStatus::StaleDocument,
                rejectedOperationId,
                "compatibility mutation object changed during presentation admission"
            );
        }
    }
    const auto expected = _document.collaborationRevisions().capture(writeSet);
    const std::string operationId = Base::Uuid::createUuid();
    auto operation = std::make_unique<CompatibilityMutationOperation>(
        std::move(callback),
        std::move(options.postcondition),
        std::move(options.transactionLabel));
    const std::string operationType(operation->typeId());
    PreparedEdit edit(PreparedEdit::ConstructionKey {},
                      1,
                      operationId,
                      identity.instanceId,
                      identity.lifecycleEpoch,
                      operationType,
                      expected,
                      {},
                      writeSet,
                      std::move(effects),
                      "legacy-gui-compatibility",
                      std::move(operation));
    return preserveSerializedCallbackAdmission(_coordinator.commitOnDocumentThreadWithOptions(
        edit,
        /*requireDetachedPreparationSupport=*/false,
        mutation.scope == CollaborationCompatibilityScope::Structural,
        options.recomputePolicy,
        /*retainUndoHistory=*/true,
        /*nestInCallerTransaction=*/false,
        std::move(mutationTarget)
    ));
}

DocumentCommitResult DocumentCollaborationService::serializeCompatibilityCallback(
    CollaborationCompatibilityCallback callback)
{
    const std::string operationId = "serialized-gui-compatibility";
    auto lifecyclePin = pinDocumentAccess();
    if (!lifecyclePin) {
        return rejectedCompatibilityCommit(
            DocumentCommitStatus::StaleDocument,
            operationId,
            "document close has sealed serialized compatibility access");
    }
    if (auto rejected = rejectSerializedCompatibilityDispatch(operationId)) {
        return std::move(*rejected);
    }
    return DocumentCollaborationService::invokeCollaborationOnDocumentThread<DocumentCommitResult>(
        _document,
        [this, callback = std::move(callback)]() mutable {
            return serializeCompatibilityCallbackOnDocumentThread(std::move(callback));
        });
}

DocumentCommitResult DocumentCollaborationService::serializeAtomicCompatibilityCallback(
    std::vector<CollaborationAtomicPresentationWrite> allowedWrites,
    CollaborationAtomicCompatibilityCallback callback)
{
    const std::string operationId = "atomic-gui-compatibility";
    auto lifecyclePin = pinDocumentAccess();
    if (!lifecyclePin) {
        return rejectedCompatibilityCommit(
            DocumentCommitStatus::StaleDocument,
            operationId,
            "document close has sealed atomic compatibility access");
    }
    if (auto rejected = rejectSerializedCompatibilityDispatch(operationId)) {
        return std::move(*rejected);
    }
    return DocumentCollaborationService::invokeCollaborationOnDocumentThread<DocumentCommitResult>(
        _document,
        [this,
         allowedWrites = std::move(allowedWrites),
         callback = std::move(callback)]() mutable {
            return serializeAtomicCompatibilityCallbackOnDocumentThread(
                std::move(allowedWrites), std::move(callback));
        });
}

DocumentCommitResult
DocumentCollaborationService::serializeCompatibilityCallbackOnDocumentThread(
    CollaborationCompatibilityCallback callback)
{
    const std::string operationId = "serialized-gui-compatibility";
    if (!_document.isCollaborationOwnerThread()) {
        return rejectedCompatibilityCommit(
            DocumentCommitStatus::Unsupported,
            operationId,
            "serialized compatibility was not dispatched to the document owner thread");
    }
    if (!callback) {
        return rejectedCompatibilityCommit(DocumentCommitStatus::InvalidPreparedEdit,
                                           operationId,
                                           "serialized compatibility callback is required");
    }

    std::lock_guard lock(_document.collaborationCommitMutex());
    if (_document.collaborationIdentity().state != DocumentLifecycleState::Live) {
        return rejectedCompatibilityCommit(DocumentCommitStatus::StaleDocument,
                                           operationId,
                                           "serialized compatibility targets a non-live document");
    }
    if (_document.collaborationNotificationsReplaying()) {
        return rejectedCompatibilityCommit(
            DocumentCommitStatus::Busy,
            operationId,
            "a committed collaboration boundary is notifying observers");
    }
    try {
        SerializedCompatibilityCallbackScope serializedCallback;
        callback();
    }
    catch (const Base::Exception& exception) {
        return rejectedCompatibilityCommit(
            DocumentCommitStatus::ApplyFailed,
            operationId,
            std::string("serialized compatibility callback failed: ") + exception.what());
    }
    catch (const std::exception& exception) {
        return rejectedCompatibilityCommit(
            DocumentCommitStatus::ApplyFailed,
            operationId,
            std::string("serialized compatibility callback failed: ") + exception.what());
    }
    catch (...) {
        return rejectedCompatibilityCommit(DocumentCommitStatus::ApplyFailed,
                                           operationId,
                                           "unknown serialized compatibility callback failure");
    }
    return rejectedCompatibilityCommit(DocumentCommitStatus::Committed,
                                       operationId,
                                       "compatibility callback serialized without model revision");
}

DocumentCommitResult
DocumentCollaborationService::serializeAtomicCompatibilityCallbackOnDocumentThread(
    std::vector<CollaborationAtomicPresentationWrite> allowedWrites,
    CollaborationAtomicCompatibilityCallback callback)
{
    const std::string operationId = "atomic-gui-compatibility";
    if (!_document.isCollaborationOwnerThread()) {
        return rejectedCompatibilityCommit(
            DocumentCommitStatus::Unsupported,
            operationId,
            "atomic compatibility was not dispatched to the document owner thread");
    }
    if (!callback) {
        return rejectedCompatibilityCommit(DocumentCommitStatus::InvalidPreparedEdit,
                                           operationId,
                                           "atomic compatibility callback is required");
    }

    std::unique_lock lock(_document.collaborationCommitMutex());
    const auto identity = _document.collaborationIdentity();
    if (identity.state != DocumentLifecycleState::Live) {
        return rejectedCompatibilityCommit(DocumentCommitStatus::StaleDocument,
                                           operationId,
                                           "atomic compatibility targets a non-live document");
    }
    if (_document.collaborationNotificationsReplaying()) {
        return rejectedCompatibilityCommit(
            DocumentCommitStatus::Busy,
            operationId,
            "a committed collaboration boundary is notifying observers");
    }
    if (_document.collaborationCommitPoisoned()) {
        return rejectedCompatibilityCommit(DocumentCommitStatus::RollbackFailed,
                                           operationId,
                                           _document.collaborationCommitPoisonDiagnostic());
    }
    if (_document.hasPendingTransaction() || _document.transacting()
        || _document.getBookedTransactionID() != 0 || _document.isTransactionLocked()) {
        return rejectedCompatibilityCommit(DocumentCommitStatus::Busy,
                                           operationId,
                                           "document already has a native transaction in progress");
    }
    if (_document.mustExecute()) {
        try {
            lock.unlock();
            {
                std::optional<Base::PyGILStateRelease> release;
                if (Py_IsInitialized() && PyGILState_Check()) {
                    release.emplace();
                }
                bool recomputeError = false;
                for (int pass = 0; pass < 2 && _document.mustExecute(); ++pass) {
                    static_cast<void>(_document.recompute({}, pass > 0, &recomputeError));
                }
            }
            lock.lock();
        }
        catch (const Base::Exception& exception) {
            return rejectedCompatibilityCommit(
                DocumentCommitStatus::Busy,
                operationId,
                std::string("atomic compatibility could not settle pending recompute work: ")
                    + exception.what());
        }
        catch (const std::exception& exception) {
            return rejectedCompatibilityCommit(
                DocumentCommitStatus::Busy,
                operationId,
                std::string("atomic compatibility could not settle pending recompute work: ")
                    + exception.what());
        }
        // No transaction/audit has begun yet. Revalidate every admission
        // condition after settlement has temporarily released serialization.
        const auto settledIdentity = _document.collaborationIdentity();
        if (settledIdentity.state != DocumentLifecycleState::Live
            || settledIdentity.instanceId != identity.instanceId
            || settledIdentity.lifecycleEpoch != identity.lifecycleEpoch) {
            return rejectedCompatibilityCommit(
                DocumentCommitStatus::StaleDocument,
                operationId,
                "atomic compatibility document changed during recompute settlement");
        }
        if (_document.collaborationNotificationsReplaying()) {
            return rejectedCompatibilityCommit(
                DocumentCommitStatus::Busy,
                operationId,
                "a committed collaboration boundary is notifying observers");
        }
        if (_document.collaborationCommitPoisoned()) {
            return rejectedCompatibilityCommit(DocumentCommitStatus::RollbackFailed,
                                               operationId,
                                               _document.collaborationCommitPoisonDiagnostic());
        }
        if (_document.hasPendingTransaction() || _document.transacting()
            || _document.getBookedTransactionID() != 0 || _document.isTransactionLocked()) {
            return rejectedCompatibilityCommit(DocumentCommitStatus::Busy,
                                               operationId,
                                               "document already has a native transaction in progress");
        }
        if (_document.mustExecute()) {
            return rejectedCompatibilityCommit(
                DocumentCommitStatus::Busy,
                operationId,
                "document has pending recompute work outside atomic compatibility");
        }
    }

    std::unique_ptr<Internal::PreparedLabelReferenceUpdates> labelUpdates;
    try {
        labelUpdates.reset(new Internal::PreparedLabelReferenceUpdates(_document, true));
        _atomicCompatibilityObjectFingerprint.clear();
        const auto objects = _document.getObjects();
        _atomicCompatibilityObjectFingerprint.reserve(objects.size());
        for (const auto* object : objects) {
            if (object && object->getNameInDocument()) {
                _atomicCompatibilityObjectFingerprint.emplace_back(
                    object->getNameInDocument(),
                    _document.collaborationObjectIdentity(*object));
            }
        }
        std::ranges::sort(_atomicCompatibilityObjectFingerprint);
        _document.beginCollaborationCommitNotificationBarrier();
    }
    catch (const Base::Exception& exception) {
        return rejectedCompatibilityCommit(
            DocumentCommitStatus::ApplyFailed,
            operationId,
            std::string("starting atomic compatibility failed: ") + exception.what());
    }
    catch (const std::exception& exception) {
        return rejectedCompatibilityCommit(
            DocumentCommitStatus::ApplyFailed,
            operationId,
            std::string("starting atomic compatibility failed: ") + exception.what());
    }

    const bool priorSuppression = _document.collaborationRevisionPublicationSuppressed();
    _document.setCollaborationRevisionPublicationSuppressed(true);
    bool cleanupRequired = true;
    const auto clearAtomicState = [this]() noexcept {
        _document.endCollaborationPreparedAtomicPresentationAudit();
        _atomicCompatibilityActive = false;
        _atomicCompatibilityCommitInvoked = false;
        _atomicCompatibilityCommitted = false;
        _atomicCompatibilityOwner = {};
        _atomicCompatibilityObjectFingerprint.clear();
    };
    const auto emergencyCleanup = [this, priorSuppression, &clearAtomicState, &labelUpdates](
                                      bool* required) noexcept {
        if (!*required) {
            return;
        }
        const bool committed = _atomicCompatibilityCommitted;
        if (!committed) {
            const auto rollback = _coordinator.rollbackNativeCommitTransaction(false);
            if (!rollback.restored) {
                _document.poisonCollaborationCommit(rollback.diagnostic.data());
            }
        }
        clearAtomicState();
        _document.setCollaborationRevisionPublicationSuppressed(priorSuppression);
        labelUpdates->finish(committed);
        _document.finishCollaborationCommitNotificationBarrier(committed);
    };
    std::unique_ptr<bool, decltype(emergencyCleanup)> cleanupGuard(&cleanupRequired,
                                                                  emergencyCleanup);

    try {
        if (_coordinator.openNativeCommitTransaction(
                "Atomic shared-presentation compatibility", true)
            == 0) {
            clearAtomicState();
            _document.setCollaborationRevisionPublicationSuppressed(priorSuppression);
            labelUpdates->finish(false);
            _document.finishCollaborationCommitNotificationBarrier(false);
            cleanupRequired = false;
            return rejectedCompatibilityCommit(DocumentCommitStatus::Busy,
                                               operationId,
                                               "document refused to open the native transaction");
        }
        _document.beginCollaborationPreparedAtomicPresentationAudit(
            std::move(allowedWrites));
        _atomicCompatibilityActive = true;
        _atomicCompatibilityOwner = std::this_thread::get_id();
    }
    catch (const LivePresentationRefreshInProgress& exception) {
        // Audit admission precedes callback work, but the private transaction
        // is already open. Restore it before exposing a retryable refusal.
        const auto rollback = _coordinator.rollbackNativeCommitTransaction(false);
        clearAtomicState();
        _document.setCollaborationRevisionPublicationSuppressed(priorSuppression);
        labelUpdates->finish(false);
        _document.finishCollaborationCommitNotificationBarrier(false);
        cleanupRequired = false;
        if (!rollback.restored) {
            _document.poisonCollaborationCommit(rollback.diagnostic.data());
        }
        if (_document.collaborationCommitPoisoned()) {
            return rejectedCompatibilityCommit(
                DocumentCommitStatus::RollbackFailed,
                operationId,
                _document.collaborationCommitPoisonDiagnostic());
        }
        auto result = rejectedCompatibilityCommit(
            DocumentCommitStatus::Busy, operationId, exception.what());
        result.presentationAdmissionDeferred = exception.deferrable();
        return preserveSerializedCallbackAdmission(std::move(result));
    }
    catch (const Base::Exception& exception) {
        return rejectedCompatibilityCommit(
            DocumentCommitStatus::ApplyFailed,
            operationId,
            std::string("opening atomic native transaction failed: ") + exception.what());
    }
    catch (const std::exception& exception) {
        return rejectedCompatibilityCommit(
            DocumentCommitStatus::ApplyFailed,
            operationId,
            std::string("opening atomic native transaction failed: ") + exception.what());
    }
    catch (...) {
        return rejectedCompatibilityCommit(DocumentCommitStatus::ApplyFailed,
                                           operationId,
                                           "opening atomic native transaction failed");
    }

    std::string callbackFailure;
    try {
        SerializedCompatibilityCallbackScope serializedCallback;
        callback();
    }
    catch (const Base::Exception& exception) {
        callbackFailure = exception.what();
    }
    catch (const std::exception& exception) {
        callbackFailure = exception.what();
    }
    catch (...) {
        callbackFailure = "unknown exception";
    }

    if (_atomicCompatibilityCommitted) {
        if (!callbackFailure.empty()) {
            _document.poisonCollaborationCommit(
                "atomic cross-domain callback failed after native commit");
        }
        clearAtomicState();
        _document.setCollaborationRevisionPublicationSuppressed(priorSuppression);
        labelUpdates->finish(true);
        _document.finishCollaborationCommitNotificationBarrier(true);
        cleanupRequired = false;
        if (!callbackFailure.empty()) {
            return rejectedCompatibilityCommit(
                DocumentCommitStatus::RollbackFailed,
                operationId,
                std::string("atomic callback failed after native commit: ") + callbackFailure);
        }
        return rejectedCompatibilityCommit(DocumentCommitStatus::Committed,
                                           operationId,
                                           "atomic compatibility transaction committed");
    }

    const auto rollback = _coordinator.rollbackNativeCommitTransaction(false);
    clearAtomicState();
    _document.setCollaborationRevisionPublicationSuppressed(priorSuppression);
    labelUpdates->finish(false);
    _document.finishCollaborationCommitNotificationBarrier(false);
    cleanupRequired = false;
    if (!rollback.restored) {
        _document.poisonCollaborationCommit(rollback.diagnostic.data());
        return rejectedCompatibilityCommit(
            DocumentCommitStatus::RollbackFailed,
            operationId,
            std::string("atomic compatibility rollback failed: ")
                + rollback.diagnostic.data());
    }
    if (_document.collaborationCommitPoisoned()) {
        return rejectedCompatibilityCommit(DocumentCommitStatus::RollbackFailed,
                                           operationId,
                                           _document.collaborationCommitPoisonDiagnostic());
    }
    return rejectedCompatibilityCommit(
        DocumentCommitStatus::ApplyFailed,
        operationId,
        callbackFailure.empty()
            ? "atomic compatibility ended before its private native commit step"
            : std::string("atomic compatibility callback failed: ") + callbackFailure);
}

CollaborationAtomicCommitPointResult
DocumentCollaborationService::commitAtomicCompatibilityTransaction()
{
    CollaborationAtomicCommitPointResult result;
    if (!_atomicCompatibilityActive
        || _atomicCompatibilityOwner != std::this_thread::get_id()
        || !_document.isCollaborationOwnerThread()) {
        result.diagnostic =
            "atomic native commit step is not active on the document owner thread";
        return result;
    }
    if (_atomicCompatibilityCommitInvoked) {
        result.diagnostic = "atomic native commit step was invoked more than once";
        return result;
    }
    _atomicCompatibilityCommitInvoked = true;

    if (_document.collaborationAtomicPresentationAuditViolated()) {
        result.diagnostic =
            "atomic presentation callback attempted an undeclared presentation or model/structural App mutation";
        return result;
    }
    if (_document.mustExecute()) {
        result.diagnostic =
            "atomic presentation callback left pending App recompute work";
        return result;
    }
    try {
        std::vector<std::pair<std::string, std::string>> currentFingerprint;
        const auto objects = _document.getObjects();
        currentFingerprint.reserve(objects.size());
        for (const auto* object : objects) {
            if (object && object->getNameInDocument()) {
                currentFingerprint.emplace_back(
                    object->getNameInDocument(),
                    _document.collaborationObjectIdentity(*object));
            }
        }
        std::ranges::sort(currentFingerprint);
        if (currentFingerprint != _atomicCompatibilityObjectFingerprint) {
            result.diagnostic =
                "atomic presentation callback changed App document membership or identity";
            return result;
        }
        _document.prepareCollaborationCommitFinalization();
    }
    catch (const Base::Exception& exception) {
        result.diagnostic =
            std::string("atomic commit finalization preparation failed: ") + exception.what();
        return result;
    }
    catch (const std::exception& exception) {
        result.diagnostic =
            std::string("atomic commit finalization preparation failed: ") + exception.what();
        return result;
    }
    try {
        if (!_coordinator.commitNativeCommitTransaction(true)) {
            if (!_document.hasPendingTransaction()) {
                _document.poisonCollaborationCommit(
                    "atomic native commit was refused after consuming its transaction");
            }
            result.diagnostic = "atomic native transaction commit was refused";
            return result;
        }
        _atomicCompatibilityCommitted = true;
        result.committed = true;
        return result;
    }
    catch (const std::exception& exception) {
        result.diagnostic =
            std::string("atomic native transaction commit failed: ") + exception.what();
    }
    catch (...) {
        result.diagnostic = "atomic native transaction commit failed";
    }
    if (!_document.hasPendingTransaction()) {
        _document.poisonCollaborationCommit(
            "atomic native commit failed after consuming its transaction");
    }
    return result;
}

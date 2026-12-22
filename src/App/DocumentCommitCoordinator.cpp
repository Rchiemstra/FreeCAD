// SPDX-License-Identifier: LGPL-2.1-or-later

#include "DocumentCommitCoordinator.h"
#include "private/PreparedLabelReferenceUpdates.h"
#include "NativeRecomputeErrors.h"

#include "CollaborativeOperation.h"
#include "Document.h"
#include "DocumentCollaborationService.h"
#include "DocumentExecutionLane.h"
#include "DocumentObject.h"
#include "DocumentWouldBlock.h"
#include "MainThreadSignal.h"
#include "MutationClassification.h"
#include "PreparedEdit.h"
#include "private/DocumentP.h"

#include <Base/Exception.h>

#include <algorithm>
#include <cstdio>
#include <exception>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string_view>
#include <type_traits>
#include <typeinfo>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace App::Internal
{
namespace
{
thread_local NativeRecomputeRequestCapture* active = nullptr;
}

NativeRecomputeRequestCapture::NativeRecomputeRequestCapture(
    Document& document, NativeRecomputeRequests& requests)
    : previous(active), document(document), requests(requests)
{
    active = this;
}

NativeRecomputeRequestCapture::~NativeRecomputeRequestCapture()
{
    active = previous;
}

void NativeRecomputeRequestCapture::record(const DocumentObject& object)
{
    for (auto* capture = active; capture; capture = capture->previous) {
        if (object.getDocument() == &capture->document) {
            capture->requests.insert(&object);
        }
    }
}
}

namespace
{

using KeySet =
    std::unordered_set<App::DocumentRevisionKey, App::DocumentRevisionKeyHash>;

static_assert(noexcept(std::declval<std::vector<App::DocumentRevisionObservation>&>() =
                       std::declval<std::vector<App::DocumentRevisionObservation>&&>()));
static_assert(std::is_nothrow_move_constructible_v<App::DocumentCommitResult>);

KeySet asKeySet(const std::vector<App::DocumentRevisionKey>& keys)
{
    KeySet result;
    result.reserve(keys.size());
    for (const auto& key : keys) {
        if (!key.valid() || !result.insert(key).second) {
            return {};
        }
    }
    return result;
}

bool effectsExactlyCoverWrites(
    const std::vector<App::DocumentRevisionPublicationRequest>& effects,
    const std::vector<App::DocumentRevisionKey>& writeSet)
{
    if (effects.size() != writeSet.size()) {
        return false;
    }

    KeySet effectKeys;
    effectKeys.reserve(effects.size());
    for (const auto& effect : effects) {
        if (!effect.key.valid() || effect.revisionDelta == 0
            || !effectKeys.insert(effect.key).second) {
            return false;
        }
    }
    const auto writes = asKeySet(writeSet);
    return writes.size() == writeSet.size() && effectKeys == writes;
}

App::DocumentCommitResult makeResult(App::DocumentCommitStatus status,
                                     const App::PreparedEdit& edit,
                                     std::string message)
{
    App::DocumentCommitResult result;
    result.status = status;
    result.operationId = edit.operationId();
    result.message = std::move(message);
    return result;
}

App::DocumentCommitResult makeConflictResult(
    const App::PreparedEdit& edit,
    std::string message,
    std::vector<App::DocumentRevisionConflict> conflicts)
{
    return {App::DocumentCommitStatus::Conflict,
            edit.operationId(),
            std::move(message),
            std::move(conflicts),
            {}};
}

std::string stageFailure(std::string_view stage, const char* detail)
{
    std::string message(stage);
    message += ": ";
    message += detail ? detail : "unknown failure";
    return message;
}

std::string pendingRecomputeDetail(App::Document& document, std::string message)
{
    bool first = true;
    for (auto* object : document.getObjects()) {
        if (!object || (!object->isTouched() && object->mustExecute() == 0)) {
            continue;
        }
        message += first ? ": " : ", ";
        first = false;
        const char* name = object->getNameInDocument();
        message += name && *name ? name : "<unnamed>";
        message += " [";
        message += object->getStatusString();
        message += "]";
    }
    return message;
}

// The plan pendingTransactionRecomputeTargets() returns includes the link
// graph around dirty work. Its derived pass executes dirty members and their
// downstream dependents; settling a member enforces recompute on its in-list
// (Document::settleRecomputedFeature). A dependent left outside
// the plan therefore stays touched once the authoritative recompute finishes,
// and the postcondition guard in commitOnDocumentThreadWithOptions() rejects
// the commit for a leftover the plan itself created. Closing the seed set
// under both link directions to a fixed point guarantees no link crosses the
// boundary of the selection, so settling any member can only enforce another
// member already in the plan. Clean upstream inputs are admitted to the
// selection without being forced to execute.
void closeRecomputeSelectionUnderLinkGraph(App::Document& document,
                                           std::vector<App::DocumentObject*> pending,
                                           std::unordered_set<App::DocumentObject*>& selected)
{
    // Pointer membership is checked before dereferencing any graph neighbour.
    // The calling commit owns the document's serialized mutation boundary.
    const auto& objects = document.getObjects();
    const std::unordered_set<App::DocumentObject*> localObjects(objects.begin(), objects.end());
    while (!pending.empty()) {
        auto* object = pending.back();
        pending.pop_back();
        if (!object || !localObjects.contains(object) || !object->isAttachedToDocument()) {
            continue;
        }
        if (!selected.insert(object).second) {
            continue;
        }
        for (auto* neighbour : object->getLocalInListSnapshot()) {
            pending.push_back(neighbour);
        }
        for (auto* neighbour : object->getOutList()) {
            pending.push_back(neighbour);
        }
    }
}

bool collaborationRuntimeTypeIsSerializable(const App::DocumentObject& object)
{
    try {
        std::unique_ptr<App::DocumentObject> registered(
            static_cast<App::DocumentObject*>(object.getTypeId().createInstance()));
        if (!registered) {
            return false;
        }
        const App::DocumentObject& registeredRef = *registered;
        return typeid(registeredRef) == typeid(object);
    }
    catch (...) {
        return false;
    }
}

std::vector<App::DocumentObject*> pendingTransactionRecomputeTargets(
    App::Document& document,
    const App::Internal::NativeRecomputeErrors* baseline = nullptr,
    const App::Internal::NativeRecomputeRequests* fresh = nullptr)
{
    const auto objects = document.getObjects();
    std::unordered_set<App::DocumentObject*> selected;
    std::vector<App::DocumentObject*> pending;
    selected.reserve(objects.size());
    for (auto* object : objects) {
        if (object
            && (object->isTouched() || object->mustExecute()
                || (fresh && fresh->contains(object))
                || document.collaborationTransactionOwnsNewObject(*object))) {
            // Only unchanged terminal errors may sit out this plan. Repeated
            // touches and dirty-cell cache updates are fresh requests even when
            // neither the touch bit nor the undo transaction changes.
            if (baseline && baseline->contains(object)
                && (!fresh || !fresh->contains(object))) {
                continue;
            }
            pending.push_back(object);
        }
    }
    closeRecomputeSelectionUnderLinkGraph(document, std::move(pending), selected);

    std::vector<App::DocumentObject*> targets;
    targets.reserve(selected.size());
    for (auto* object : objects) {
        if (selected.contains(object)) {
            targets.push_back(object);
        }
    }
    return targets;
}

struct PostconditionObjectState
{
    App::DocumentObject* object {nullptr};
    unsigned long status {0};
    bool touched {false};
};

struct PostconditionDocumentState
{
    std::vector<PostconditionObjectState> objects;
    App::DocumentObject* activeObject {nullptr};
    App::DocumentFileState fileState {App::DocumentFileState::NotSaved};
    App::DocumentFileChanges fileChanges;
    bool pendingRecompute {false};
};

PostconditionDocumentState capturePostconditionState(App::Document& document)
{
    PostconditionDocumentState state;
    const auto objects = document.getObjects();
    state.objects.reserve(objects.size());
    for (auto* object : objects) {
        state.objects.push_back({object, object->getStatus(), object->isTouched()});
    }
    state.activeObject = document.getActiveObject();
    state.fileState = document.getFileChangeState();
    state.fileChanges = document.getPendingFileChanges();
    state.pendingRecompute = document.mustExecute();
    return state;
}

bool postconditionStateUnchanged(App::Document& document,
                                 const PostconditionDocumentState& before)
{
    const auto objects = document.getObjects();
    if (objects.size() != before.objects.size()
        || document.getActiveObject() != before.activeObject
        || document.getFileChangeState() != before.fileState
        || document.getPendingFileChanges().toUnderlyingType()
            != before.fileChanges.toUnderlyingType()
        || document.mustExecute() != before.pendingRecompute) {
        return false;
    }
    for (std::size_t index = 0; index < objects.size(); ++index) {
        const auto& expected = before.objects[index];
        if (objects[index] != expected.object
            || objects[index]->getStatus() != expected.status
            || objects[index]->isTouched() != expected.touched) {
            return false;
        }
    }
    return true;
}

}  // namespace

std::atomic<App::DocumentCommitCoordinator::PostReservationTestHook>
    App::DocumentCommitCoordinator::_postReservationTestHook {nullptr};
std::atomic<App::DocumentCommitCoordinator::PreReservationTestHook>
    App::DocumentCommitCoordinator::_preReservationTestHook {nullptr};

using namespace App;

const char* App::documentCommitStatusName(DocumentCommitStatus status) noexcept
{
    switch (status) {
        case DocumentCommitStatus::Committed:
            return "Committed";
        case DocumentCommitStatus::StaleDocument:
            return "StaleDocument";
        case DocumentCommitStatus::InvalidPreparedEdit:
            return "InvalidPreparedEdit";
        case DocumentCommitStatus::Conflict:
            return "Conflict";
        case DocumentCommitStatus::Cancelled:
            return "Cancelled";
        case DocumentCommitStatus::Unsupported:
            return "Unsupported";
        case DocumentCommitStatus::Busy:
            return "Busy";
        case DocumentCommitStatus::ApplyFailed:
            return "ApplyFailed";
        case DocumentCommitStatus::RecomputeFailed:
            return "RecomputeFailed";
        case DocumentCommitStatus::PostconditionFailed:
            return "PostconditionFailed";
        case DocumentCommitStatus::PublicationFailed:
            return "PublicationFailed";
        case DocumentCommitStatus::RollbackFailed:
            return "RollbackFailed";
    }
    return "Unknown";
}

DocumentCommitCoordinator::DocumentCommitCoordinator(Document& document) noexcept
    : _document(document)
{}

Document& DocumentCommitCoordinator::document() const noexcept
{
    return _document;
}

int DocumentCommitCoordinator::openCompatibilityTransaction(
    TransactionName name,
    const int transactionId)
{
    return _document.openCompatibilityTransactionImpl(std::move(name), transactionId);
}

int DocumentCommitCoordinator::openMutationTransaction(
    std::string name,
    const int transactionId)
{
    return _document._openTransaction(std::move(name), transactionId);
}

int DocumentCommitCoordinator::setActiveCompatibilityTransaction(
    TransactionName name,
    const int transactionId)
{
    return _document.setActiveCompatibilityTransactionImpl(std::move(name), transactionId);
}

void DocumentCommitCoordinator::commitCompatibilityTransaction()
{
    _document.commitCompatibilityTransactionImpl();
}

void DocumentCommitCoordinator::abortCompatibilityTransaction()
{
    _document.abortCompatibilityTransactionImpl();
}

bool DocumentCommitCoordinator::undoCompatibilityTransaction(const int transactionId)
{
    return Internal::PreparedLabelReferenceUpdates::replay(_document, true, transactionId, transactionId == 0);
}

bool DocumentCommitCoordinator::redoCompatibilityTransaction(const int transactionId)
{
    return Internal::PreparedLabelReferenceUpdates::replay(_document, false, transactionId, transactionId == 0);
}

void DocumentCommitCoordinator::clearCompatibilityTransactionHistory()
{
    _document.clearCompatibilityTransactionHistoryImpl();
}

bool DocumentCommitCoordinator::commitApplicationTransaction()
{
    return _document._commitTransaction();
}

void DocumentCommitCoordinator::abortApplicationTransaction()
{
    _document._abortTransaction();
}

int DocumentCommitCoordinator::openNativeCommitTransaction(
    std::string name,
    const bool retainUndoHistory)
{
    return _document.openCollaborationCommitTransaction(
        std::move(name), retainUndoHistory);
}

bool DocumentCommitCoordinator::commitNativeCommitTransaction(
    const bool retainUndoHistory)
{
    return _document.commitCollaborationCommitTransaction(retainUndoHistory);
}

CollaborationRollbackResult DocumentCommitCoordinator::rollbackNativeCommitTransaction(
    const bool preservePendingRecompute) noexcept
{
    auto rollback = _document.rollbackCollaborationTransaction();
    if (!rollback.restored || preservePendingRecompute || !_document.mustExecute()) {
        return rollback;
    }
    // A terminal native error is the restored boundary, not unfinished work.
    // Stabilizing it would retry the same failed work unnecessarily. A new
    // stabilization transaction captures its own rollback snapshot, but an
    // already terminal boundary can retain its exact error/dependency state.
    try {
        const auto errors = Internal::captureNativeRecomputeErrors(_document);
        if (!errors.empty()
            && Internal::pendingRecomputeMatchesNativeErrors(_document, errors)) {
            return rollback;
        }
    }
    catch (...) {
        // The initial checked rollback already restored the boundary. A failed
        // optional classification must not start another recovery transaction.
        return rollback;
    }
    auto recomputeTargets = pendingTransactionRecomputeTargets(_document);
    if (recomputeTargets.empty()) {
        // Undo can leave Enforce/Touch without a touched-object plan. Clearing
        // that leftover here (publication is still suppressed) keeps a later
        // Python settle_stable_read_boundary from publishing a follow-up
        // UnknownModelMutation recompute. This is not a failed restore.
        try {
            _document.purgeTouched();
        }
        catch (...) {
        }
        return rollback;
    }

    const auto recordStabilizationFailure = [&](const char* stage,
                                                const char* detail = nullptr) noexcept {
        std::snprintf(rollback.diagnostic.data(),
                      rollback.diagnostic.size(),
                      "%s%s%s; exact pre-commit boundary restored",
                      stage,
                      detail ? ": " : "",
                      detail ? detail : "");
    };
    const auto restoreFailedStabilization = [&]() noexcept {
        if (!_document.hasPendingTransaction()) {
            return true;
        }
        const auto recovery = _document.rollbackCollaborationTransaction();
        if (recovery.restored) {
            return true;
        }
        rollback = recovery;
        return false;
    };

    try {
        if (openNativeCommitTransaction("Detached rollback stabilization", false) == 0) {
            recordStabilizationFailure("rollback stabilization transaction was refused");
            return rollback;
        }

        bool recomputeHasError = false;
        {
            auto derivedRecompute = _document.openCollaborationDerivedRecomputeGrant();
            static_cast<void>(
                _document.recompute(recomputeTargets, true, &recomputeHasError));
        }
        if (recomputeHasError) {
            if (restoreFailedStabilization()) {
                recordStabilizationFailure("detached rollback stabilization failed");
            }
            return rollback;
        }

        _document.prepareCollaborationCommitFinalization();
        if (!commitNativeCommitTransaction(false)) {
            if (restoreFailedStabilization()) {
                recordStabilizationFailure("rollback stabilization commit was refused");
            }
        }
    }
    catch (const Base::Exception& exception) {
        if (restoreFailedStabilization()) {
            recordStabilizationFailure("rollback stabilization failed", exception.what());
        }
    }
    catch (const std::exception& exception) {
        if (restoreFailedStabilization()) {
            recordStabilizationFailure("rollback stabilization failed", exception.what());
        }
    }
    catch (...) {
        if (restoreFailedStabilization()) {
            recordStabilizationFailure("rollback stabilization failed with an unknown exception");
        }
    }
    return rollback;
}

DocumentCommitResult DocumentCommitCoordinator::commit(const PreparedEdit& edit)
{
    return commitWithPreparationPolicy(edit, true, false);
}

DocumentCommitResult DocumentCommitCoordinator::commitRecompute(const PreparedEdit& edit)
{
    if (_document.collaborationDerivedRecomputeGranted()) {
        return commitDerivedRecomputeInActiveTransaction(edit);
    }
    // A full recompute owns the single externally visible stable boundary.
    // Per-feature coordinator commits remain atomic, but their intermediate
    // stable signals are deferred until RecomputeHandle finalization.
    auto stableNotificationDeferral =
        _document.openCollaborationRecomputeStableNotificationDeferral();
    return commitWithPreparationPolicyAndOptions(
        edit,
        false,
        false,
        CollaborationCompatibilityRecomputePolicy::Deferred,
        false,
        /*nestInCallerTransaction=*/true);
}

DocumentCommitResult DocumentCommitCoordinator::commitCompatibility(
    const PreparedEdit& edit,
    const bool structural)
{
    return commitCompatibilityWithPolicy(
        edit, structural, CollaborationCompatibilityRecomputePolicy::Eager);
}

DocumentCommitResult DocumentCommitCoordinator::commitCompatibilityWithPolicy(
    const PreparedEdit& edit,
    const bool structural,
    const CollaborationCompatibilityRecomputePolicy recomputePolicy)
{
    return commitCompatibilityWithOptions(edit, structural, recomputePolicy);
}

std::unique_ptr<CollaborationPreparedMutationTargetScope>
DocumentCommitCoordinator::acquireCompatibilityMutationTarget()
{
    return std::unique_ptr<CollaborationPreparedMutationTargetScope>(
        new CollaborationPreparedMutationTargetScope(_document)
    );
}

DocumentCommitResult DocumentCommitCoordinator::commitCompatibilityWithOptions(
    const PreparedEdit& edit,
    const bool structural,
    const CollaborationCompatibilityRecomputePolicy recomputePolicy)
{
    return commitWithPreparationPolicyAndOptions(
        edit, false, structural, recomputePolicy);
}

DocumentCommitResult DocumentCommitCoordinator::commitWithPreparationPolicy(
    const PreparedEdit& edit,
    const bool requireDetachedPreparationSupport,
    const bool structuralCompatibility)
{
    return commitWithPreparationPolicyAndRecompute(
        edit,
        requireDetachedPreparationSupport,
        structuralCompatibility,
        CollaborationCompatibilityRecomputePolicy::Eager);
}

DocumentCommitResult DocumentCommitCoordinator::commitWithPreparationPolicyAndRecompute(
    const PreparedEdit& edit,
    const bool requireDetachedPreparationSupport,
    const bool structuralCompatibility,
    const CollaborationCompatibilityRecomputePolicy recomputePolicy)
{
    return commitWithPreparationPolicyAndOptions(
        edit,
        requireDetachedPreparationSupport,
        structuralCompatibility,
        recomputePolicy);
}

DocumentCommitResult DocumentCommitCoordinator::commitWithPreparationPolicyAndOptions(
    const PreparedEdit& edit,
    const bool requireDetachedPreparationSupport,
    const bool structuralCompatibility,
    const CollaborationCompatibilityRecomputePolicy recomputePolicy,
    const bool retainUndoHistory,
    const bool nestInCallerTransaction)
{
    const auto commitOnOwner = [&]() {
        return commitOnDocumentThreadWithOptions(edit,
                                                 requireDetachedPreparationSupport,
                                                 structuralCompatibility,
                                                 recomputePolicy,
                                                 retainUndoHistory,
                                                 nestInCallerTransaction,
                                                 {});
    };

    if (_document.isCollaborationOwnerThread()) {
        return commitOnOwner();
    }
    if (DocumentExecutionLane* lane = _document.executionLane()) {
        DocumentWouldBlock::throwIfGuiThread(
            "DocumentCommitCoordinator::commitWithPreparationPolicyAndOptions()",
            "Document.commitEditAsync() / DocumentHandle::trySubmit()");
        return lane->dispatchToOwner(commitOnOwner);
    }
    if (!MainThreadSignalConfig::hasHooks() && !_document.isCollaborationOwnerThread()) {
        return makeResult(DocumentCommitStatus::Unsupported,
                          edit,
                          "off-owner collaboration commit requires a document-thread dispatcher");
    }
    if (MainThreadSignalConfig::isMainThread()) {
        return commitOnOwner();
    }

    Internal::SetterOwnerDispatchScope setterOwnerDispatch(_document);
    std::optional<DocumentCommitResult> result;
    std::exception_ptr failure;
    {
        std::optional<Base::PyGILStateRelease> release;
        if (Py_IsInitialized() && PyGILState_Check()) {
            release.emplace();
        }
        MainThreadSignalConfig::invoke(
            [this,
             &edit,
             &result,
             &failure,
              requireDetachedPreparationSupport,
              structuralCompatibility,
              recomputePolicy,
              retainUndoHistory,
              nestInCallerTransaction] {
                try {
                    result.emplace(commitOnDocumentThreadWithOptions(
                        edit,
                        requireDetachedPreparationSupport,
                        structuralCompatibility,
                        recomputePolicy,
                        retainUndoHistory,
                        nestInCallerTransaction,
                        {}));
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

DocumentCommitResult DocumentCommitCoordinator::commitOnDocumentThread(
    const PreparedEdit& edit,
    const bool requireDetachedPreparationSupport,
    const bool structuralCompatibility)
{
    return commitOnDocumentThreadWithRecompute(
        edit,
        requireDetachedPreparationSupport,
        structuralCompatibility,
        CollaborationCompatibilityRecomputePolicy::Eager);
}

DocumentCommitResult DocumentCommitCoordinator::commitOnDocumentThreadWithRecompute(
    const PreparedEdit& edit,
    const bool requireDetachedPreparationSupport,
    const bool structuralCompatibility,
    const CollaborationCompatibilityRecomputePolicy recomputePolicy)
{
    return commitOnDocumentThreadWithOptions(edit,
                                             requireDetachedPreparationSupport,
                                             structuralCompatibility,
                                             recomputePolicy,
                                             true,
                                             false,
                                             {});
}

DocumentCommitResult
DocumentCommitCoordinator::commitDerivedRecomputeInActiveTransaction(
    const PreparedEdit& edit)
{
    if (!_document.isCollaborationOwnerThread()) {
        return makeResult(DocumentCommitStatus::Unsupported,
                          edit,
                          "derived recompute was not dispatched to the document owner thread");
    }
    if (!_document.collaborationDerivedRecomputeGranted()
        || !_document.hasPendingTransaction()
        || !_document.collaborationRevisionPublicationSuppressed()) {
        return makeResult(DocumentCommitStatus::Busy,
                          edit,
                          "derived recompute requires the active coordinator transaction");
    }
    if (_document.collaborationNotificationsReplaying()) {
        return makeResult(DocumentCommitStatus::Busy,
                          edit,
                          "a committed collaboration boundary is notifying observers");
    }
    if (_document.collaborationCommitPoisoned()) {
        return makeResult(DocumentCommitStatus::RollbackFailed,
                          edit,
                          _document.collaborationCommitPoisonDiagnostic());
    }

    std::optional<DocumentIdentity> identity;
    try {
        identity = _document.collaborationIdentity();
    }
    catch (const Base::Exception& exception) {
        return makeResult(DocumentCommitStatus::StaleDocument,
                          edit,
                          stageFailure("document identity unavailable", exception.what()));
    }
    catch (const std::exception& exception) {
        return makeResult(DocumentCommitStatus::StaleDocument,
                          edit,
                          stageFailure("document identity unavailable", exception.what()));
    }
    if (!identity || identity->instanceId != edit.documentInstanceId()
        || identity->lifecycleEpoch != edit.lifecycleEpoch()
        || identity->state != DocumentLifecycleState::Live) {
        return makeResult(DocumentCommitStatus::StaleDocument,
                          edit,
                          "prepared recompute targets a stale or non-live document instance");
    }

    const auto& operation = edit.operation();
    if (operation.typeId().empty() || operation.typeId() != edit.operationType()) {
        return makeResult(DocumentCommitStatus::InvalidPreparedEdit,
                          edit,
                          "prepared recompute payload does not match its declared type");
    }
    const auto& declaredEffects = edit.publicationEffects();
    if (!effectsExactlyCoverWrites(declaredEffects, edit.writeSet())) {
        return makeResult(
            DocumentCommitStatus::InvalidPreparedEdit,
            edit,
            "recompute revision effects must exactly match the declared write set");
    }
    auto conflicts = _document.collaborationRevisions().validate(edit.expectedRevisions());
    if (!conflicts.empty()) {
        return makeConflictResult(edit,
                                  "recompute revisions changed before derived commit",
                                  std::move(conflicts));
    }

    try {
        operation.apply(_document);
    }
    catch (const Base::Exception& exception) {
        return makeResult(DocumentCommitStatus::ApplyFailed,
                          edit,
                          stageFailure("derived recompute apply failed", exception.what()));
    }
    catch (const std::exception& exception) {
        return makeResult(DocumentCommitStatus::ApplyFailed,
                          edit,
                          stageFailure("derived recompute apply failed", exception.what()));
    }
    catch (...) {
        return makeResult(DocumentCommitStatus::ApplyFailed,
                          edit,
                          "derived recompute apply failed with an unknown exception");
    }
    if (!_document.hasPendingTransaction()) {
        _document.poisonCollaborationCommit(
            "derived recompute escaped its coordinator transaction");
        return makeResult(DocumentCommitStatus::RollbackFailed,
                          edit,
                          "derived recompute escaped its coordinator transaction");
    }

    CollaborativePostconditionResult postcondition;
    bool postconditionMutationAttempted = false;
    try {
        const auto postconditionState = capturePostconditionState(_document);
        _document.beginCollaborationPreparedReadOnlyPostconditionAudit();
        try {
            postcondition = operation.checkPostcondition(_document);
            postconditionMutationAttempted =
                _document.collaborationAtomicPresentationAuditViolated()
                || !postconditionStateUnchanged(_document, postconditionState);
        }
        catch (...) {
            postconditionMutationAttempted =
                postconditionMutationAttempted
                || _document.collaborationAtomicPresentationAuditViolated();
            _document.endCollaborationPreparedAtomicPresentationAudit();
            if (!postconditionMutationAttempted) {
                throw;
            }
        }
        _document.endCollaborationPreparedAtomicPresentationAudit();
    }
    catch (const Base::Exception& exception) {
        return makeResult(DocumentCommitStatus::PostconditionFailed,
                          edit,
                          stageFailure("derived recompute postcondition failed",
                                       exception.what()));
    }
    catch (const std::exception& exception) {
        return makeResult(DocumentCommitStatus::PostconditionFailed,
                          edit,
                          stageFailure("derived recompute postcondition failed",
                                       exception.what()));
    }
    catch (...) {
        return makeResult(DocumentCommitStatus::PostconditionFailed,
                          edit,
                          "derived recompute postcondition failed with an unknown exception");
    }
    if (postconditionMutationAttempted) {
        return makeResult(DocumentCommitStatus::PostconditionFailed,
                          edit,
                          "derived recompute postcondition attempted to mutate document state");
    }
    if (!postcondition.satisfied) {
        return makeResult(DocumentCommitStatus::PostconditionFailed,
                          edit,
                          postcondition.message.empty()
                              ? "derived recompute postcondition was not satisfied"
                              : std::move(postcondition.message));
    }
    if (_document.getMutationReadiness().pendingRemoval) {
        return makeResult(DocumentCommitStatus::PostconditionFailed,
                          edit,
                          "derived recompute left pending object removal work");
    }

    // The outer PreparedEdit already owns the authoritative, frozen semantic
    // closure for this mutation and its downstream recompute.  A worker result
    // may apply values inside that transaction, but it must not widen the
    // outer publication with result-local property details.
    return makeResult(DocumentCommitStatus::Committed,
                      edit,
                      "derived recompute applied in the active coordinator transaction");
}

std::optional<DocumentCommitResult> DocumentCommitCoordinator::rejectCommitPrerequisites(
    const DocumentInstanceId instanceId,
    const DocumentLifecycleEpoch lifecycleEpoch,
    const std::string& operationId,
    const bool requireDetachedPreparationSupport,
    const bool nestInCallerTransaction
)
{
    const auto reject = [&](DocumentCommitStatus status, std::string message) {
        DocumentCommitResult result;
        result.status = status;
        result.operationId = operationId;
        result.message = std::move(message);
        return result;
    };
    // Lifecycle validation deliberately precedes every call into the typed
    // payload. A stale payload cannot inspect or mutate a replacement or
    // closing document.
    std::optional<DocumentIdentity> identity;
    try {
        identity = _document.collaborationIdentity();
    }
    catch (const Base::Exception& exception) {
        return reject(
            DocumentCommitStatus::StaleDocument,
            stageFailure("document identity unavailable", exception.what())
        );
    }
    catch (const std::exception& exception) {
        return reject(
            DocumentCommitStatus::StaleDocument,
            stageFailure("document identity unavailable", exception.what())
        );
    }
    if (!identity || identity->instanceId != instanceId
        || identity->lifecycleEpoch != lifecycleEpoch
        || identity->state != DocumentLifecycleState::Live) {
        return reject(
            DocumentCommitStatus::StaleDocument,
            "prepared edit targets a stale or non-live document instance"
        );
    }

    if (_document.collaborationNotificationsReplaying()) {
        return reject(
            DocumentCommitStatus::Busy,
            "a committed collaboration boundary is notifying observers"
        );
    }
    if (_document.collaborationCommitPoisoned()) {
        return reject(
            DocumentCommitStatus::RollbackFailed,
            _document.collaborationCommitPoisonDiagnostic()
        );
    }

    if (requireDetachedPreparationSupport && !_document.collaborationPreparationSupported()) {
        return reject(
            DocumentCommitStatus::Unsupported,
            "document contains a mutable Python payload that cannot be prepared"
        );
    }
    const bool nativeTransactionInProgress = _document.transacting()
        || _document.isTransactionLocked()
        || (!nestInCallerTransaction
            && (_document.hasPendingTransaction()
                || _document.getBookedTransactionID() != 0));
    if (nativeTransactionInProgress) {
        return reject(
            DocumentCommitStatus::Busy,
            "document already has a native transaction in progress"
        );
    }
    return std::nullopt;
}

DocumentCommitResult DocumentCommitCoordinator::commitOnDocumentThreadWithOptions(
    const PreparedEdit& edit,
    const bool requireDetachedPreparationSupport,
    const bool structuralCompatibility,
    const CollaborationCompatibilityRecomputePolicy recomputePolicy,
    const bool retainUndoHistory,
    const bool nestInCallerTransaction,
    std::unique_ptr<CollaborationPreparedMutationTargetScope> mutationTarget
)
{
    if (!_document.isCollaborationOwnerThread()) {
        return makeResult(
            DocumentCommitStatus::Unsupported,
            edit,
            "collaboration commit was not dispatched to the document owner thread"
        );
    }
    std::lock_guard<std::recursive_mutex> serialized(_document.collaborationCommitMutex());

    if (auto rejected = rejectCommitPrerequisites(
            edit.documentInstanceId(),
            edit.lifecycleEpoch(),
            edit.operationId(),
            requireDetachedPreparationSupport,
            nestInCallerTransaction
        )) {
        return std::move(*rejected);
    }
    // An undo transaction that is merely *open* is not a conflict. It is how
    // every GUI command groups its edits, and refusing here made every
    // recompute inside one a silent no-op. Set it aside and run this commit in
    // a nested transaction of its own, so a rollback can still undo exactly
    // this commit without touching the caller's edits; the nested transaction
    // is folded back into the caller's when it commits, leaving one undo step.
    struct ParkedTransactionGuard
    {
        Document& document;
        bool parked;
        ~ParkedTransactionGuard()
        {
            if (parked) {
                // A no-op once the commit folded the nested transaction in;
                // on any other exit it hands the caller's transaction back.
                document.restoreParkedTransactionAfterNestedCommit();
            }
        }
    } parkedTransactionGuard {
        _document,
        nestInCallerTransaction && _document.parkTransactionForNestedCommit()};
    if (recomputePolicy != CollaborationCompatibilityRecomputePolicy::Eager
        && recomputePolicy != CollaborationCompatibilityRecomputePolicy::Deferred) {
        return makeResult(DocumentCommitStatus::InvalidPreparedEdit,
                          edit,
                          "compatibility mutation has an unknown recompute policy");
    }
    const auto& operation = edit.operation();
    if (operation.typeId().empty() || operation.typeId() != edit.operationType()) {
        return makeResult(DocumentCommitStatus::InvalidPreparedEdit,
                          edit,
                          "prepared operation payload does not match its declared type");
    }

    const auto& declaredEffects = edit.publicationEffects();
    if (!effectsExactlyCoverWrites(declaredEffects, edit.writeSet())) {
        return makeResult(
            DocumentCommitStatus::InvalidPreparedEdit,
            edit,
            "revision effects must be duplicate-free and exactly match the declared write set");
    }

    auto conflicts = _document.collaborationRevisions().validate(edit.expectedRevisions());
    if (!conflicts.empty()) {
        return makeConflictResult(edit,
                                  "one or more semantic revisions changed before commit",
                                  std::move(conflicts));
    }
    try {
        if (!mutationTarget) {
            mutationTarget = acquireCompatibilityMutationTarget();
        }
    }
    catch (const LivePresentationRefreshInProgress& exception) {
        auto result = makeResult(DocumentCommitStatus::Busy,
                                 edit,
                                 stageFailure("binding commit mutation target failed",
                                              exception.what()));
        // No transaction, pending recompute settlement or payload apply has
        // started. All other Busy results remain terminal.
        result.presentationAdmissionDeferred = exception.deferrable();
        return result;
    }
    catch (const Base::Exception& exception) {
        return makeResult(DocumentCommitStatus::Busy,
                          edit,
                          stageFailure("binding commit mutation target failed",
                                       exception.what()));
    }
    catch (const std::exception& exception) {
        return makeResult(DocumentCommitStatus::Busy,
                          edit,
                          stageFailure("binding commit mutation target failed",
                                       exception.what()));
    }

    // Revalidate expected revisions once the mutation target owns the process,
    // so any writer drained during target acquisition causes Conflict before
    // recompute settlement, transaction open, or operation.apply().
    conflicts = _document.collaborationRevisions().validate(edit.expectedRevisions());
    if (!conflicts.empty()) {
        return makeConflictResult(edit,
                                  "one or more semantic revisions changed before commit",
                                  std::move(conflicts));
    }

    // The eager recompute below is scoped to transaction-owned new objects
    // and work made pending by operation.apply(), plus downstream dependents.
    // Start only from a clean boundary so that scoped capture is complete.
    // Revision conflicts take precedence over this admission state so a
    // changed dependency still receives the more precise terminal result.
    const bool preexistingPendingRecompute = _document.mustExecute();
    const auto boundaryReadiness = _document.getMutationReadiness();
    if (boundaryReadiness.recomputing) {
        return makeResult(DocumentCommitStatus::Busy,
                          edit,
                          "document recompute teardown is still active");
    }
    if (boundaryReadiness.pendingRemoval) {
        return makeResult(DocumentCommitStatus::Busy,
                          edit,
                          "document has pending object removal work");
    }
    if (recomputePolicy == CollaborationCompatibilityRecomputePolicy::Eager
        && preexistingPendingRecompute) {
        // Prepared edit sessions (requireDetachedPreparationSupport) must observe
        // leftover mustExecute and fail closed. Compatibility and typed native
        // RPC paths settle on the owner thread here so a caller-side recompute
        // hop from another thread cannot race the lane boundary.
        if (!requireDetachedPreparationSupport
            && !Internal::pendingRecomputeMatchesNativeErrors(
                _document, Internal::captureNativeRecomputeErrors(_document))) {
            try {
                bool recomputeError = false;
                for (int pass = 0; pass < 2 && _document.mustExecute(); ++pass) {
                    static_cast<void>(_document.recompute({}, pass > 0, &recomputeError));
                }
            }
            catch (const Base::Exception& exception) {
                return makeResult(
                    DocumentCommitStatus::Busy,
                    edit,
                    stageFailure(
                        "compatibility mutation could not settle pending recompute work",
                        exception.what()));
            }
            catch (const std::exception& exception) {
                return makeResult(
                    DocumentCommitStatus::Busy,
                    edit,
                    stageFailure(
                        "compatibility mutation could not settle pending recompute work",
                        exception.what()));
            }
        }
        if (_document.mustExecute()
            && (requireDetachedPreparationSupport
                || !Internal::pendingRecomputeMatchesNativeErrors(
                    _document, Internal::captureNativeRecomputeErrors(_document)))) {
            return makeResult(DocumentCommitStatus::Busy,
                              edit,
                              "document has pending recompute work outside the prepared operation");
        }
    }

    Internal::PreparedLabelReferenceUpdates labelReferenceUpdates(_document, retainUndoHistory);
    try {
        _document.beginCollaborationCommitNotificationBarrier();
    }
    catch (const Base::Exception& exception) {
        return makeResult(DocumentCommitStatus::ApplyFailed,
                          edit,
                          stageFailure("starting commit notification barrier failed",
                                       exception.what()));
    }
    catch (const std::exception& exception) {
        return makeResult(DocumentCommitStatus::ApplyFailed,
                          edit,
                          stageFailure("starting commit notification barrier failed",
                                       exception.what()));
    }

    const bool priorSuppression = _document.collaborationRevisionPublicationSuppressed();
    _document.setCollaborationRevisionPublicationSuppressed(true);
    const bool preservePendingRecomputeOnRollback =
        recomputePolicy == CollaborationCompatibilityRecomputePolicy::Deferred
        && preexistingPendingRecompute;
    const auto rollbackTransaction = [this, preservePendingRecomputeOnRollback,
                                      &labelReferenceUpdates]() noexcept {
        auto result = rollbackNativeCommitTransaction(preservePendingRecomputeOnRollback);
        if (!labelReferenceUpdates.rollback()) {
            result.restored = false;
            std::snprintf(result.diagnostic.data(), result.diagnostic.size(),
                          "dependent label reference rollback failed");
        }
        return result;
    };

    bool cleanupRequired = true;
    const auto emergencyCleanup =
        [this,
         priorSuppression,
         &rollbackTransaction,
         &labelReferenceUpdates,
         &mutationTarget](bool* required) noexcept {
        if (!*required) {
            return;
        }
        const auto rollback = rollbackTransaction();
        if (!rollback.restored) {
            _document.poisonCollaborationCommit(rollback.diagnostic.data());
        }
        _document.setCollaborationRevisionPublicationSuppressed(priorSuppression);
        mutationTarget.reset();
        labelReferenceUpdates.finish(false);
        _document.finishCollaborationCommitNotificationBarrier(false);
    };
    std::unique_ptr<bool, decltype(emergencyCleanup)> cleanupGuard(&cleanupRequired,
                                                                  emergencyCleanup);

    const auto restoreSuppression = [&]() noexcept {
        _document.setCollaborationRevisionPublicationSuppressed(priorSuppression);
    };
    const auto discardNotifications = [&]() noexcept {
        // A stable observer can synchronously resume unrelated document work.
        // Release the thread-local target before finish emits that event.
        mutationTarget.reset();
        labelReferenceUpdates.finish(false);
        _document.finishCollaborationCommitNotificationBarrier(false);
    };
    const auto abortAndRestore = [&](DocumentCommitResult result) {
        const auto rollback = rollbackTransaction();
        restoreSuppression();
        if (!rollback.restored) {
            _document.poisonCollaborationCommit(rollback.diagnostic.data());
            std::string message = "original ";
            message += documentCommitStatusName(result.status);
            message += ": ";
            message += result.message;
            message += "; rollback failed: ";
            message += rollback.diagnostic.data();
            result = makeResult(DocumentCommitStatus::RollbackFailed,
                                edit,
                                std::move(message));
        }
        discardNotifications();
        cleanupRequired = false;
        return result;
    };
    const auto abortRestoreAndRethrow = [&](std::string_view originalStage) {
        const auto rollback = rollbackTransaction();
        restoreSuppression();
        if (!rollback.restored) {
            _document.poisonCollaborationCommit(rollback.diagnostic.data());
            std::string message(originalStage);
            message += "; rollback failed: ";
            message += rollback.diagnostic.data();
            discardNotifications();
            cleanupRequired = false;
            std::throw_with_nested(std::runtime_error(std::move(message)));
        }
        discardNotifications();
        cleanupRequired = false;
        throw;
    };

    try {
        const auto label = edit.operation().transactionLabel();
        const std::string transactionName = label.empty()
            ? "Collaborative operation " + edit.operationId()
            : std::string(label);
        if (openNativeCommitTransaction(transactionName, retainUndoHistory) == 0) {
            restoreSuppression();
            discardNotifications();
            cleanupRequired = false;
            return makeResult(DocumentCommitStatus::Busy,
                              edit,
                              "document refused to open the native transaction");
        }
    }
    catch (const Base::Exception& exception) {
        return abortAndRestore(makeResult(DocumentCommitStatus::ApplyFailed,
                                          edit,
                                          stageFailure("opening transaction failed",
                                                       exception.what())));
    }
    catch (const std::exception& exception) {
        return abortAndRestore(makeResult(DocumentCommitStatus::ApplyFailed,
                                          edit,
                                          stageFailure("opening transaction failed",
                                                       exception.what())));
    }
    catch (...) {
        abortRestoreAndRethrow("unknown failure while opening native transaction");
    }

    // Native expression failures (for example a closed external source) are
    // part of the pre-commit boundary. An exact rollback to that same error
    // is repairable, rather than evidence of escaped Python Proxy state.
    const auto preexistingNativeErrors = Internal::captureNativeRecomputeErrors(_document);
    std::unordered_set<App::DocumentObject*> preexistingObjects;
    for (auto* object : _document.getObjects()) {
        preexistingObjects.insert(object);
    }
    const auto finishFailedRecompute = [&](DocumentCommitResult result) {
        // KEEP BOTH. Restore first: a recompute error whose document state
        // rolls back stays RecomputeFailed. After that restore, a live
        // FeaturePython execute that still fails is out-of-band proxy state
        // (RollbackFailed + fence). Probe before unsuppressing publication.
        std::vector<App::DocumentObject*> liveFailureTargets;
        for (auto* object : _document.getObjects()) {
            if (!object || !preexistingObjects.contains(object)) {
                continue;
            }
            if (object->isValid() && !object->isTouched() && !object->mustRecompute()) {
                continue;
            }
            if (!collaborationRuntimeTypeIsSerializable(*object)) {
                continue;
            }
            liveFailureTargets.push_back(object);
        }

        const auto rollback = rollbackTransaction();
        if (!rollback.restored) {
            restoreSuppression();
            _document.poisonCollaborationCommit(rollback.diagnostic.data());
            std::string message = "original ";
            message += documentCommitStatusName(result.status);
            message += ": ";
            message += result.message;
            message += "; rollback failed: ";
            message += rollback.diagnostic.data();
            discardNotifications();
            cleanupRequired = false;
            return makeResult(DocumentCommitStatus::RollbackFailed,
                              edit,
                              std::move(message));
        }

        bool persistent = false;
        {
            // Sheets re-execute their transient cell schema; let them do so
            // while proving the rolled-back state, outside the transaction.
            bool& verification = _document.d->collaborationRollbackVerification;
            verification = true;
            const auto endVerification = [](bool* active) noexcept {
                *active = false;
            };
            std::unique_ptr<bool, decltype(endVerification)> verificationGuard(
                &verification,
                endVerification);
            for (auto* object : liveFailureTargets) {
                if (!object || object->getDocument() != &_document
                    || !object->isAttachedToDocument()) {
                    persistent = true;
                    break;
                }
                if (object->isError() && object->getPropertyByName("Proxy") == nullptr) {
                    const auto baseline = preexistingNativeErrors.find(object);
                    const char* error = _document.getErrorDescription(object);
                    if (baseline != preexistingNativeErrors.end() && error
                        && baseline->second == error) {
                        continue;
                    }
                }
                const bool restoredClean =
                    object->isValid() && !object->isTouched() && !object->mustRecompute();
                // Restored C++ document state does not need a live re-execute.
                // FeaturePython Proxy state is not in the undo stack, so a clean
                // restore can still fail when the probe stays armed.
                if (restoredClean && object->getPropertyByName("Proxy") == nullptr) {
                    continue;
                }
                try {
                    if (_document._recomputeFeature(object) != 0) {
                        persistent = true;
                        break;
                    }
                }
                catch (...) {
                    persistent = true;
                    break;
                }
            }
        }

        restoreSuppression();
        if (persistent) {
            _document.poisonCollaborationCommit(
                "persistent recompute failure blocked restoration");
            result = makeResult(DocumentCommitStatus::RollbackFailed,
                                edit,
                                "persistent recompute failure blocked restoration");
        }
        discardNotifications();
        cleanupRequired = false;
        return result;
    };

    Internal::NativeRecomputeRequests freshRecomputeRequests;
    try {
        Internal::NativeRecomputeRequestCapture capture(_document, freshRecomputeRequests);
        if (recomputePolicy == CollaborationCompatibilityRecomputePolicy::Deferred) {
            auto recomputeFence = _document.openCollaborationDeferredRecomputeFence();
            if (structuralCompatibility) {
                auto grant = _document.openCollaborationStructuralMutationGrant();
                operation.apply(_document);
            }
            else {
                operation.apply(_document);
            }
        }
        else if (structuralCompatibility) {
            auto grant = _document.openCollaborationStructuralMutationGrant();
            operation.apply(_document);
        }
        else {
            operation.apply(_document);
        }
    }
    catch (const Base::Exception& exception) {
        return abortAndRestore(makeResult(DocumentCommitStatus::ApplyFailed,
                                          edit,
                                          stageFailure("operation apply failed", exception.what())));
    }
    catch (const std::exception& exception) {
        return abortAndRestore(makeResult(DocumentCommitStatus::ApplyFailed,
                                          edit,
                                          stageFailure("operation apply failed", exception.what())));
    }
    catch (...) {
        abortRestoreAndRethrow("unknown operation apply failure");
    }
    if (labelReferenceUpdates.failed()) {
        return abortAndRestore(makeResult(DocumentCommitStatus::ApplyFailed,
                                          edit, "Label reference update failed"));
    }

    if (!_document.hasPendingTransaction()) {
        _document.poisonCollaborationCommit(
            "prepared operation escaped its native transaction; rollback cannot be proven");
        restoreSuppression();
        discardNotifications();
        cleanupRequired = false;
        return makeResult(DocumentCommitStatus::RollbackFailed,
                          edit,
                          "operation escaped its native transaction; rollback cannot be proven");
    }

    bool recomputeHasError = false;
    if (recomputePolicy == CollaborationCompatibilityRecomputePolicy::Eager) {
        try {
            auto recomputeTargets = pendingTransactionRecomputeTargets(
                _document,
                requireDetachedPreparationSupport ? nullptr : &preexistingNativeErrors,
                &freshRecomputeRequests);
            if (recomputeTargets.empty()) {
                _document.finalizeEmptyDetachedRecompute();
            }
            else {
                auto derivedRecompute = _document.openCollaborationDerivedRecomputeGrant();
                static_cast<void>(
                    _document.recompute(recomputeTargets, true, &recomputeHasError));
            }
        }
        catch (const Base::Exception& exception) {
            return finishFailedRecompute(makeResult(DocumentCommitStatus::RecomputeFailed,
                                                    edit,
                                                    stageFailure("document recompute failed",
                                                                 exception.what())));
        }
        catch (const std::exception& exception) {
            return finishFailedRecompute(makeResult(DocumentCommitStatus::RecomputeFailed,
                                                    edit,
                                                    stageFailure("document recompute failed",
                                                                 exception.what())));
        }
        catch (...) {
            abortRestoreAndRethrow("unknown document recompute failure");
        }
    }
    if (recomputePolicy == CollaborationCompatibilityRecomputePolicy::Eager
        && recomputeHasError) {
        std::ostringstream detail;
        detail << "document recompute reported an object error";
        bool first = true;
        for (App::DocumentObject* object : _document.getObjects()) {
            if (!object || object->isValid()) {
                continue;
            }
            detail << (first ? ": " : ", ");
            first = false;
            const char* name = object->getNameInDocument();
            detail << (name && *name ? name : "<unnamed>");
            if (const char* why = _document.getErrorDescription(object); why && *why) {
                detail << " (" << why << ")";
            }
        }
        return finishFailedRecompute(makeResult(DocumentCommitStatus::RecomputeFailed,
                                                edit,
                                                detail.str()));
    }
    if (recomputePolicy == CollaborationCompatibilityRecomputePolicy::Eager
        && !requireDetachedPreparationSupport) {
        // A failed native recompute retains Touch as a retry hint. Consume
        // that old hint before postflight only for the exact terminal errors
        // nobody requested again during apply. Fresh requests must execute and
        // have already failed above if their inputs remain unresolved.
        for (auto* object : _document.getObjects()) {
            const auto error = preexistingNativeErrors.find(object);
            if (error == preexistingNativeErrors.end() || !object->isError()
                || freshRecomputeRequests.contains(object)) {
                continue;
            }
            const char* diagnostic = _document.getErrorDescription(object);
            if (diagnostic && error->second == diagnostic && object->isTouched()) {
                object->purgeTouched();
            }
        }
    }
    if (recomputePolicy == CollaborationCompatibilityRecomputePolicy::Eager
        && _document.mustExecute()
        && (requireDetachedPreparationSupport
            || !Internal::pendingRecomputeMatchesNativeErrors(
                _document, preexistingNativeErrors, &freshRecomputeRequests))) {
        return abortAndRestore(makeResult(
            DocumentCommitStatus::RecomputeFailed,
            edit,
            pendingRecomputeDetail(
                _document,
                "document still has pending recompute work after the authoritative recompute")));
    }

    CollaborativePostconditionResult postcondition;
    bool postconditionMutationAttempted = false;
    try {
        const auto postconditionState = capturePostconditionState(_document);
        _document.beginCollaborationPreparedReadOnlyPostconditionAudit();
        try {
            postcondition = operation.checkPostcondition(_document);
            postconditionMutationAttempted =
                _document.collaborationAtomicPresentationAuditViolated()
                || !postconditionStateUnchanged(_document, postconditionState);
        }
        catch (...) {
            postconditionMutationAttempted =
                postconditionMutationAttempted
                || _document.collaborationAtomicPresentationAuditViolated();
            _document.endCollaborationPreparedAtomicPresentationAudit();
            if (!postconditionMutationAttempted) {
                throw;
            }
        }
        _document.endCollaborationPreparedAtomicPresentationAudit();
    }
    catch (const Base::Exception& exception) {
        return abortAndRestore(makeResult(DocumentCommitStatus::PostconditionFailed,
                                          edit,
                                          stageFailure("postcondition check failed",
                                                       exception.what())));
    }
    catch (const std::exception& exception) {
        return abortAndRestore(makeResult(DocumentCommitStatus::PostconditionFailed,
                                          edit,
                                          stageFailure("postcondition check failed",
                                                       exception.what())));
    }
    catch (...) {
        abortRestoreAndRethrow("unknown postcondition failure");
    }
    if (postconditionMutationAttempted) {
        return abortAndRestore(makeResult(
            DocumentCommitStatus::PostconditionFailed,
            edit,
            "postcondition attempted to mutate document state"));
    }
    if (recomputePolicy == CollaborationCompatibilityRecomputePolicy::Eager
        && _document.mustExecute()
        && (requireDetachedPreparationSupport
            || !Internal::pendingRecomputeMatchesNativeErrors(
                _document, preexistingNativeErrors, &freshRecomputeRequests))) {
        return abortAndRestore(makeResult(
            DocumentCommitStatus::PostconditionFailed,
            edit,
            pendingRecomputeDetail(
                _document,
                "postcondition left pending recompute work after validation")));
    }
    if (!postcondition.satisfied) {
        return abortAndRestore(makeResult(DocumentCommitStatus::PostconditionFailed,
                                          edit,
                                          postcondition.message.empty()
                                              ? "operation postcondition was not satisfied"
                                              : std::move(postcondition.message)));
    }
    if (_document.getMutationReadiness().pendingRemoval) {
        return abortAndRestore(makeResult(
            DocumentCommitStatus::PostconditionFailed,
            edit,
            "operation left pending object removal work after validation"));
    }

    std::vector<DocumentRevisionPublicationRequest> effects;
    try {
        // Recompute can perform narrowly admitted, model-specific transient
        // schema work (Spreadsheet cell properties). Read the native ledger
        // only after the authoritative recompute and read-only validation.
        auto observedStructuralEffects =
            _document.takeCollaborationObservedStructuralEffects();
        effects = declaredEffects;
        if (labelReferenceUpdates.hasLocalUpdates()) {
            effects.push_back({DocumentRevisionKey::unknownModelMutation(), std::nullopt});
        }
        effects.insert(effects.end(),
                       observedStructuralEffects.begin(),
                       observedStructuralEffects.end());
        const auto effectLess = [](const DocumentRevisionPublicationRequest& left,
                                   const DocumentRevisionPublicationRequest& right) {
            if (left.key != right.key) {
                return left.key < right.key;
            }
            return left.stableObjectIdentity < right.stableObjectIdentity;
        };
        std::sort(effects.begin(), effects.end(), effectLess);
        auto output = effects.begin();
        for (auto current = effects.begin(); current != effects.end(); ++current) {
            if (output != effects.begin()
                && (output - 1)->key == current->key
                && (output - 1)->stableObjectIdentity
                    == current->stableObjectIdentity) {
                (output - 1)->revisionDelta = std::max(
                    (output - 1)->revisionDelta, current->revisionDelta);
                continue;
            }
            if (output != current) {
                *output = std::move(*current);
            }
            ++output;
        }
        effects.erase(output, effects.end());
    }
    catch (const Base::Exception& exception) {
        return abortAndRestore(makeResult(
            DocumentCommitStatus::PublicationFailed,
            edit,
            stageFailure("structural effect ledger collection failed", exception.what())));
    }
    catch (const std::exception& exception) {
        return abortAndRestore(makeResult(
            DocumentCommitStatus::PublicationFailed,
            edit,
            stageFailure("structural effect ledger collection failed", exception.what())));
    }
    catch (...) {
        abortRestoreAndRethrow("unknown structural effect ledger collection failure");
    }

    try {
        labelReferenceUpdates.prepare();
        _document.prepareCollaborationCommitFinalization();
    }
    catch (const Base::Exception& exception) {
        return abortAndRestore(makeResult(DocumentCommitStatus::PublicationFailed,
                                          edit,
                                          stageFailure("commit finalization preparation failed",
                                                       exception.what())));
    }
    catch (const std::exception& exception) {
        return abortAndRestore(makeResult(DocumentCommitStatus::PublicationFailed,
                                          edit,
                                          stageFailure("commit finalization preparation failed",
                                                       exception.what())));
    }
    catch (...) {
        abortRestoreAndRethrow("unknown commit finalization preparation failure");
    }

    // The reservation revalidates the complete expected set and preallocates
    // a hidden publication. Its destructor cancels that publication on every
    // pre-commit return. The coordinator-private checked commit preserves an
    // explicit success bit even for a valid empty publication.
    std::optional<DocumentRevisionPublicationReservation> reservation;
    try {
        CollaborationRevisionMutationGrant revisionGrant(
            _document.collaborationRevisions());
        if (const auto hook = _preReservationTestHook.load(std::memory_order_acquire)) {
            hook();
        }
        reservation.emplace(_document.collaborationRevisions().reservePublication(
            edit.expectedRevisions(), effects));
    }
    catch (const Base::Exception& exception) {
        return abortAndRestore(makeResult(DocumentCommitStatus::PublicationFailed,
                                          edit,
                                          stageFailure("revision publication reservation failed",
                                                       exception.what())));
    }
    catch (const std::exception& exception) {
        return abortAndRestore(makeResult(DocumentCommitStatus::PublicationFailed,
                                          edit,
                                          stageFailure("revision publication reservation failed",
                                                       exception.what())));
    }
    catch (...) {
        abortRestoreAndRethrow("unknown revision publication reservation failure");
    }
    if (!reservation->ready()) {
        if (!reservation->conflicts().empty()) {
            std::vector<DocumentRevisionConflict> reservationConflicts(
                reservation->conflicts().begin(), reservation->conflicts().end());
            reservation->cancel();
            reservation.reset();
            return abortAndRestore(makeConflictResult(
                edit,
                "semantic revisions changed during commit admission",
                std::move(reservationConflicts)));
        }
        reservation->cancel();
        reservation.reset();
        return abortAndRestore(makeResult(DocumentCommitStatus::PublicationFailed,
                                          edit,
                                          "revision publication could not be reserved"));
    }

    try {
        if (const auto hook = _postReservationTestHook.load(
                std::memory_order_acquire)) {
            hook();
        }
    }
    catch (const Base::Exception& exception) {
        reservation->cancel();
        reservation.reset();
        return abortAndRestore(makeResult(
            DocumentCommitStatus::PublicationFailed,
            edit,
            stageFailure("post-reservation finalization failed", exception.what())));
    }
    catch (const std::exception& exception) {
        reservation->cancel();
        reservation.reset();
        return abortAndRestore(makeResult(
            DocumentCommitStatus::PublicationFailed,
            edit,
            stageFailure("post-reservation finalization failed", exception.what())));
    }
    catch (...) {
        reservation->cancel();
        reservation.reset();
        return abortAndRestore(makeResult(
            DocumentCommitStatus::PublicationFailed,
            edit,
            "post-reservation finalization failed with an unknown exception"));
    }

    auto result = makeResult(DocumentCommitStatus::Committed,
                             edit,
                             "prepared edit committed");
    try {
        if (!commitNativeCommitTransaction(retainUndoHistory)) {
            reservation->cancel();
            reservation.reset();
            return abortAndRestore(makeResult(DocumentCommitStatus::ApplyFailed,
                                              edit,
                                              "native transaction commit was refused"));
        }
        labelReferenceUpdates.commit();
    }
    catch (...) {
        reservation->cancel();
        reservation.reset();
        // If the transaction remains active it is still safe to abort. If a
        // native commit observer threw after consuming it, the integrator's
        // notification barrier owns final recovery and propagates the error.
        if (!_document.hasPendingTransaction()) {
            _document.poisonCollaborationCommit(
                "native transaction commit failed after consuming its transaction");
        }
        abortRestoreAndRethrow("unknown native transaction commit failure");
    }

    // Everything after the native commit is preallocated or noexcept. Publish
    // revisions before releasing deferred observers, so no observer can see a
    // committed model paired with the preceding revision state.
    bool publicationCommitted = false;
    {
        CollaborationRevisionMutationGrant revisionGrant(
            _document.collaborationRevisions());
        publicationCommitted = reservation->commitPrepared(
            result.publishedRevisions);
    }
    reservation.reset();
    if (!publicationCommitted) {
        // Native content is already durable. This path is intentionally
        // impossible under the still-bound target and private grant; if an
        // invariant is violated, quarantine the document rather than report
        // an ambiguous successful commit with missing semantic revisions.
        _document.poisonCollaborationCommit(
            "native transaction committed but semantic revision publication was denied");
        mutationTarget.reset();
        restoreSuppression();
        labelReferenceUpdates.finish(true);
        _document.finishCollaborationCommitNotificationBarrier(true);
        cleanupRequired = false;
        return makeResult(
            DocumentCommitStatus::PublicationFailed,
            edit,
            "native transaction committed but semantic revision publication failed; document quarantined");
    }

    // Deferred observer replay is outside the apply/recompute/postcondition
    // mutation boundary and may legitimately update another document.  Keep
    // the process target bound through reservation commit so no foreign direct
    // revision admission can enter the native-commit/publication interval.
    mutationTarget.reset();
    restoreSuppression();
    labelReferenceUpdates.finish(true);
    _document.finishCollaborationCommitNotificationBarrier(true);
    cleanupRequired = false;
    return result;
}

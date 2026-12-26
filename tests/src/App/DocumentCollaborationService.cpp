// SPDX-License-Identifier: LGPL-2.1-or-later

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <Base/Console.h>
#include <Base/Exception.h>
#include <Base/Interpreter.h>

#include "App/Application.h"
#include "App/CollaborativeOperationRegistry.h"
#include "App/Document.h"
#include "App/RecoverySnapshot.h"
#include "App/DocumentCollaborationService.h"
#include "App/DocumentCommitCoordinator.h"
#include "App/DocumentExecutionLane.h"
#include "App/DocumentObject.h"
#include "App/DocumentObjectGroup.h"
#include "App/DocumentWouldBlock.h"
#include "App/FeatureTest.h"
#include "App/Expression.h"
#include "App/ExpressionParser.h"
#include "App/GenericIsolatedRecompute.h"
#include "App/MutationClassification.h"
#include "App/PropertyLinks.h"
#include "App/PropertyUnits.h"
#include "App/RecoveryAdmission.h"
#include "App/RecomputeHandle.h"
#include "App/private/CollaborativeOperationRegistryInternal.h"
#include "App/private/DocumentP.h"
#include "App/private/MainThreadSignalTestHooks.h"
#include "App/private/PreparedLabelReferenceUpdates.h"
#include "App/private/RecomputeBacklinkTarget.h"
#include <src/App/InitApplication.h>
#include <src/TempDirectory.h>
#include <src/TimeScale.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <exception>
#include <filesystem>
#include <functional>
#include <future>
#include <iostream>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <stdexcept>
#include <stop_token>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#if defined(__linux__) || defined(__APPLE__)
# define FREECAD_TEST_HAS_POSIX_ISOLATION 1
# include <cerrno>
# include <csignal>
# include <cstring>
# include <fcntl.h>
# include <poll.h>
# include <spawn.h>
# include <sys/wait.h>
# include <unistd.h>
# if defined(__APPLE__)
#  include <crt_externs.h>
#  include <mach-o/dyld.h>
# else
extern char** environ;
# endif
#else
# define FREECAD_TEST_HAS_POSIX_ISOLATION 0
#endif

using namespace App;

namespace
{

Document* gPreReservationPublishDocument = nullptr;
DocumentRevisionKey gPreReservationPublishWildcard;

void publishPreReservationWildcard()
{
    static_cast<void>(gPreReservationPublishDocument->collaborationRevisions().publish(
        std::vector<DocumentRevisionKey> {gPreReservationPublishWildcard}));
}

}  // namespace

namespace App::Internal
{

void setHistoryMemberHookForTesting(void (*hook)(Document*, const char*));

#if defined(FREECAD_DOCUMENTFILEWRITER_TEST_API)
AppExport void setDocumentPathCacheTestHook(void (*hook)()) noexcept;
#endif

class LabelReferenceUpdatesTestAccess
{
public:
    static void admit(Document& source, Property& property)
    {
        PreparedLabelReferenceUpdates context(source, false);
        PreparedLabelReferenceUpdates::admit(source, property);
    }
    static void finalization(void (*hook)(Document&))
    { PreparedLabelReferenceUpdates::finalizationTestHook.store(hook); }
    static void rewrite(void (*hook)())
    { PreparedLabelReferenceUpdates::rewriteTestHook.store(hook); }
    static void historyMember(void (*hook)(Document*, const char*))
    { setHistoryMemberHookForTesting(hook); }
};

class DocumentCollaborationConcurrencyTestAccess
{
public:
    static std::recursive_mutex& commitMutex(Document& document) noexcept
    {
        return document.collaborationCommitMutex();
    }
    static int openTransactionPreservingRedo(Document& document, const char* name)
    {
        return document._openTransaction(name, 0, true);
    }
    static void beginStableRead(Document& document)
    {
        document.beginCollaborationStableReadCapture();
    }
    static void finishStableRead(Document& document) noexcept
    {
        document.finishCollaborationStableReadCapture();
    }
};

class DocumentCommitCoordinatorTestAccess
{
public:
    static CollaborationRollbackResult rollback(Document& document)
    {
        DocumentCommitCoordinator coordinator(document);
        return coordinator.rollbackNativeCommitTransaction(false);
    }

    static void setCompatibilityWaitHook(void (*hook)())
    {
        DocumentCommitCoordinator::_preCompatibilityWaitTestHook.store(hook);
    }

    static DocumentCommitResult commitWithAdmission(Document& document, const PreparedEdit& edit)
    {
        DocumentCommitCoordinator coordinator(document);
        auto admission = coordinator.acquireCompatibilityMutationTarget();
        return coordinator.commitOnDocumentThreadWithOptions(
            edit,
            false,
            false,
            CollaborationCompatibilityRecomputePolicy::Eager,
            true,
            false,
            std::move(admission)
        );
    }

    static void setPostReservationHook(void (*hook)())
    {
        DocumentCommitCoordinator::_postReservationTestHook.store(
            hook, std::memory_order_release);
    }

    static void setPreReservationHook(void (*hook)())
    {
        DocumentCommitCoordinator::_preReservationTestHook.store(
            hook, std::memory_order_release);
    }
};

class DocumentCollaborationServiceTestAccess
{
public:
    using Hook = void (*)();

    static auto makeLifecyclePin(
        const std::shared_ptr<Internal::CollaborationServiceLifetimeGate>& gate)
    {
        return std::make_unique<DocumentCollaborationService::LifecyclePin>(gate);
    }

    static void setPostSubmitHook(Hook hook)
    {
        DocumentCollaborationService::_postSubmitTestHook.store(
            hook, std::memory_order_release);
    }

    static void setPostTakeResultHook(Hook hook)
    {
        DocumentCollaborationService::_postTakeResultTestHook.store(
            hook, std::memory_order_release);
    }

    static void setPostCancelSessionHook(Hook hook)
    {
        DocumentCollaborationService::_postCancelSessionTestHook.store(
            hook, std::memory_order_release);
    }

    static void setPostLifecycleAdmissionHook(Hook hook)
    {
        DocumentCollaborationService::_postLifecycleAdmissionTestHook.store(
            hook, std::memory_order_release);
    }

    static void setPostMarkClosingHook(Hook hook)
    {
        Application::_postMarkCollaborationClosingTestHook.store(
            hook, std::memory_order_release);
    }

    static void setPreClosingHook(Hook hook)
    {
        Application::_preCollaborationClosingTestHook.store(
            hook, std::memory_order_release);
    }

    static void setPostAccessDrainHook(Hook hook)
    {
        Application::_postCollaborationAccessDrainTestHook.store(
            hook, std::memory_order_release);
    }

    static DocumentCommitResult commitRecompute(
        DocumentCollaborationService& service,
        const std::string& sessionId,
        const PreparedEdit& edit)
    {
        return service.commitRecomputeEdit(sessionId, edit);
    }

    static DocumentCommitResult serializeAtomic(
        DocumentCollaborationService& service,
        CollaborationAtomicCompatibilityCallback callback,
        std::vector<CollaborationAtomicPresentationWrite> allowedWrites = {})
    {
        return service.serializeAtomicCompatibilityCallback(
            std::move(allowedWrites), std::move(callback));
    }

    static CollaborationAtomicCommitPointResult commitAtomic(
        DocumentCollaborationService& service)
    {
        return service.commitAtomicCompatibilityTransaction();
    }

    static DocumentCollaborationService::LifecyclePin pinDocumentAccess(
        const DocumentCollaborationService& service
    )
    {
        return service.pinDocumentAccess();
    }

    static DocumentCollaborationService::LifecyclePin pinDocumentAccess(
        const DocumentCollaborationService& service, const Document* expectedDocument)
    {
        return DocumentCollaborationService::LifecyclePin(
            service.lifetimeGate(), std::optional{expectedDocument});
    }

    static auto acquireXLinkPin(const DocumentCollaborationService& service,
                                const Document* expectedDocument)
    {
        return DocumentCollaborationService::LifecyclePin::acquireForXLink(
            service.lifetimeGate(), std::optional{expectedDocument});
    }

#if defined(FREECAD_DOCUMENTFILEWRITER_TEST_API)
    static void failNextLifecycleOwnerInsert(bool fail)
    {
        DocumentCollaborationService::_failNextLifecycleOwnerInsertForTesting.store(fail);
    }

    static void unregisterDocumentLifetime(Document& document)
    {
        GetApplication().unregisterCollaborationServiceLifetime(
            &document.collaborationService());
    }

    static std::shared_ptr<CollaborationServiceLifetimeGate> lifetimeGate(
        const DocumentCollaborationService& service)
    {
        return service.lifetimeGate();
    }

    static auto pinRegisteredGate(std::shared_ptr<CollaborationServiceLifetimeGate> gate)
    {
        return DocumentCollaborationService::LifecyclePin(std::move(gate));
    }
#endif
};

void setPostMarkClosingHookForTesting(void (*hook)())
{
    DocumentCollaborationServiceTestAccess::setPostMarkClosingHook(hook);
}

void setPostLifecycleAdmissionHookForTesting(void (*hook)())
{
    DocumentCollaborationServiceTestAccess::setPostLifecycleAdmissionHook(hook);
}

class DocumentStructuralCompatibilityTestAccess
{
public:
    static auto readXLinkObject(Document& document, const char* name)
    {
        return document.readXLinkObject(name);
    }

    static bool hasXLinkReader(const DocumentObject& object)
    {
        std::lock_guard lock(recomputeBacklinkMutex());
        return object._recomputeBacklinkTarget->xlinkReaders != 0;
    }

    // Prototype only: a producer gets this value from an already pinned,
    // registered owner lane; it never receives a target object pointer.
    struct LookupSnapshot
    {
        enum class Status { Found, Missing, StaleDocument, Busy } status {Status::Busy};
        DocumentIdentity document;
        long objectId {0};
        std::uint64_t attachmentId {0};
        std::weak_ptr<RecomputeBacklinkTarget> token;
    };

    static LookupSnapshot lookupPinnedOwner(
        Document& document, const DocumentIdentity& expected, const std::string& name)
    {
        if (!document.isCollaborationOwnerThread()) {
            throw std::logic_error("lookup requires the target owner lane");
        }
        std::unique_lock commit(document.collaborationCommitMutex(), std::try_to_lock);
        if (!commit.owns_lock()) {
            return {};
        }
        std::shared_lock graph(document.d->documentGraphMutex, std::try_to_lock);
        if (!graph.owns_lock()) {
            return {};
        }
        LookupSnapshot result;
        result.document = document.collaborationIdentity();
        if (result.document != expected || result.document.state != DocumentLifecycleState::Live) {
            result.status = LookupSnapshot::Status::StaleDocument;
            return result;
        }
        auto* object = document.getObject(name.c_str());
        if (!object) {
            result.status = LookupSnapshot::Status::Missing;
            return result;
        }
        std::lock_guard adjacency(recomputeBacklinkMutex());
        const auto token = object->_recomputeBacklinkTarget;
        if (!token || !token->attached || token->ownerDocument != &document
            || token->object != object || token->documentInstanceId != expected.instanceId
            || token->objectId == 0 || token->attachmentId == 0) {
            return result;
        }
        result.status = LookupSnapshot::Status::Found;
        result.objectId = token->objectId;
        result.attachmentId = token->attachmentId;
        result.token = token;
        return result;
    }

    static void settleWithBarrier(
        Document& document,
        DocumentObject& object,
        const std::function<void()>& afterSettle,
        bool commit = true
    )
    {
        onOwner(document, [&] {
            std::lock_guard lock(document.collaborationCommitMutex());
            document.beginCollaborationCommitNotificationBarrier();
            try {
                document.settleRecomputedFeature(object);
                afterSettle();
            }
            catch (...) {
                document.finishCollaborationCommitNotificationBarrier(false);
                throw;
            }
            document.finishCollaborationCommitNotificationBarrier(commit);
        });
    }

    static void settleWithoutBarrier(Document& document, DocumentObject& object)
    {
        onOwner(document, [&] { document.settleRecomputedFeature(object); });
    }

    static void setLifecycleMutationBlockDepth(Document& document, unsigned int depth)
    {
        document.d->collaborationLifecycleMutationBlockDepth.store(
            depth, std::memory_order_release);
    }

    static bool commitCoordinatorTransaction(Document& document)
    {
        return document.commitCollaborationCommitTransaction(true);
    }

    static void poisonDeferredExternalRecomputeSource(
        const CollaborationDeferredExternalRecompute& record)
    {
        Document::poisonDeferredExternalRecomputeSource(record);
    }

    static void executeDeferredExternalRecompute(
        const CollaborationDeferredExternalRecompute& record)
    {
        Document::executeDeferredExternalRecompute(record);
    }

    static void enqueueDeferredExternalRecompute(
        Document& document,
        const CollaborationDeferredExternalRecompute& record)
    {
        document.enqueueDeferredExternalRecompute(record);
    }

    static std::weak_ptr<Internal::RecomputeBacklinkTarget> backlinkTarget(
        DocumentObject& object)
    {
        return object._recomputeBacklinkTarget;
    }

    static void markPropertyTouched(DocumentObject& object, const char* property)
    {
        object.setTouched(property);
    }

    static void addRecomputeBacklink(
        DocumentObject& object,
        std::weak_ptr<Internal::RecomputeBacklinkTarget> token)
    {
        std::lock_guard lock(Internal::recomputeBacklinkMutex());
        object._recomputeBacklinkTarget->recomputeBacklinks.emplace_back(std::move(token));
    }

    static std::size_t recomputeBacklinkCount(DocumentObject& object)
    {
        std::lock_guard lock(Internal::recomputeBacklinkMutex());
        return object._recomputeBacklinkTarget->recomputeBacklinks.size();
    }

    static void truncateRecomputeBacklinks(DocumentObject& object, std::size_t count)
    {
        std::lock_guard lock(Internal::recomputeBacklinkMutex());
        object._recomputeBacklinkTarget->recomputeBacklinks.resize(count);
    }

    static void addPropertyBacklinkWithoutToken(DocumentObject& object)
    {
        std::lock_guard lock(Internal::recomputeBacklinkMutex());
        object._recomputeBacklinkTarget->inListProp.emplace_back(&object, "Float", &object, "Float");
    }

    static void addPropertyBacklink(
        DocumentObject& object,
        std::weak_ptr<Internal::RecomputeBacklinkTarget> token,
        std::string fromProp,
        std::string toProp)
    {
        std::lock_guard lock(Internal::recomputeBacklinkMutex());
        object._recomputeBacklinkTarget->inListProp.emplace_back(&object, std::move(fromProp), &object, std::move(toProp));
        object._recomputeBacklinkTarget->recomputePropertyBacklinks.emplace_back(std::move(token));
    }

    static std::pair<std::size_t, std::size_t> propertyBacklinkCounts(DocumentObject& object)
    {
        std::lock_guard lock(Internal::recomputeBacklinkMutex());
        return {object._recomputeBacklinkTarget->inListProp.size(), object._recomputeBacklinkTarget->recomputePropertyBacklinks.size()};
    }

    static void removeBackLink(DocumentObject& object, DocumentObject* other)
    {
        object._removeBackLink(other);
    }

    static void addBackLink(DocumentObject& object, DocumentObject* other)
    {
        object._addBackLink(other);
    }

    static void addBackLinkProp(
        DocumentObject& object,
        const char* property,
        DocumentObject* other,
        const char* myProperty)
    {
        object._addBackLinkProp(property, other, myProperty);
    }

    static void removeBackLinkProp(
        DocumentObject& object,
        const char* property,
        DocumentObject* other,
        const char* myProperty)
    {
        object._removeBackLinkProp(property, other, myProperty);
    }

    static void destroyDocument(Document& document)
    {
        delete &document;
    }

    static Document* createDocument(const char* name, const char* label)
    {
        return new Document(name, label);
    }

    static void truncatePropertyBacklinks(
        DocumentObject& object,
        std::size_t listSize,
        std::size_t tokenSize)
    {
        std::lock_guard lock(Internal::recomputeBacklinkMutex());
        if (object._recomputeBacklinkTarget->inListProp.size() > listSize) {
            object._recomputeBacklinkTarget->inListProp.erase(
                object._recomputeBacklinkTarget->inListProp.begin() + static_cast<std::ptrdiff_t>(listSize),
                object._recomputeBacklinkTarget->inListProp.end());
        }
        object._recomputeBacklinkTarget->recomputePropertyBacklinks.resize(tokenSize);
    }

    static CollaborationRollbackResult failedStabilization(
        Document& document, DocumentObject& target, bool clearError = false)
    {
        return onOwner(document, [&] {
            beginBoundary(document, true);
            if (clearError) {
                auto* existing = static_cast<FeatureTest*>(document.getObject("ExistingError"));
                existing->ExceptionType.setValue(0);
                auto derived = document.openCollaborationDerivedRecomputeGrant();
                document.recompute({existing});
            }
            target.Label.setValue("Transient label");
            document.applyCollaborationRecomputeFailure(target, "transient mutation error");
            const auto result = DocumentCommitCoordinatorTestAccess::rollback(document);
            endBoundary(document);
            return result;
        });
    }

    /** Probe grant on the calling thread (no lane hop). */
    static std::string grantDiagnosticOnCallingThread(Document& document)
    {
        try {
            auto grant = document.openCollaborationStructuralMutationGrant();
            return "accepted";
        }
        catch (const Base::Exception& exception) {
            return exception.what();
        }
    }

    /** Probe grant on the document owner thread (lane when present). */
    static std::string grantDiagnostic(Document& document)
    {
        return onOwner(document, [&] { return grantDiagnosticOnCallingThread(document); });
    }

    static std::string withoutTransaction(Document& document)
    {
        return onOwner(document, [&] {
            document.beginCollaborationCommitNotificationBarrier();
            document.setCollaborationRevisionPublicationSuppressed(true);
            const auto diagnostic = grantDiagnosticOnCallingThread(document);
            document.setCollaborationRevisionPublicationSuppressed(false);
            document.finishCollaborationCommitNotificationBarrier(false);
            return diagnostic;
        });
    }

    static std::string withoutRevisionSuppression(Document& document)
    {
        return onOwner(document, [&] {
            beginBoundary(document, false);
            const auto diagnostic = grantDiagnosticOnCallingThread(document);
            endBoundary(document);
            return diagnostic;
        });
    }

    static std::string withForeignStableRead(Document& document)
    {
        return onOwner(document, [&] {
            beginBoundary(document, true);
            document.beginCollaborationStableReadCapture();
            const auto diagnostic = grantDiagnosticOnCallingThread(document);
            document.finishCollaborationStableReadCapture();
            endBoundary(document);
            return diagnostic;
        });
    }

    static std::string duringAtomicPresentationAudit(Document& document)
    {
        return onOwner(document, [&] {
            beginBoundary(document, true);
            document.beginCollaborationAtomicPresentationAudit({});
            const auto diagnostic = grantDiagnosticOnCallingThread(document);
            document.endCollaborationAtomicPresentationAudit();
            endBoundary(document);
            return diagnostic;
        });
    }

    static std::string onPoisonedDocument(Document& document)
    {
        return onOwner(document, [&] {
            beginBoundary(document, true);
            document.poisonCollaborationCommit("test poison");
            const auto diagnostic = grantDiagnosticOnCallingThread(document);
            endBoundary(document);
            return diagnostic;
        });
    }

    static std::string reentrant(Document& document)
    {
        return onOwner(document, [&] {
            beginBoundary(document, true);
            std::string diagnostic;
            {
                auto grant = document.openCollaborationStructuralMutationGrant();
                diagnostic = grantDiagnosticOnCallingThread(document);
            }
            endBoundary(document);
            return diagnostic;
        });
    }

private:
    template<typename Fn>
    static auto onOwner(Document& document, Fn&& fn) -> decltype(fn())
    {
        if (DocumentExecutionLane* lane = document.executionLane();
            lane && !lane->isOwnerThread()) {
            return lane->dispatchToOwner(std::forward<Fn>(fn));
        }
        return std::forward<Fn>(fn)();
    }

    static void beginBoundary(Document& document, bool suppressRevisions)
    {
        document.beginCollaborationCommitNotificationBarrier();
        document.setCollaborationRevisionPublicationSuppressed(suppressRevisions);
        if (document.openCollaborationCommitTransaction("structural grant test", true) == 0) {
            throw std::runtime_error("test failed to open collaboration transaction");
        }
    }

    static void endBoundary(Document& document)
    {
        if (document.hasPendingTransaction()) {
            static_cast<void>(document.rollbackCollaborationTransaction());
        }
        document.setCollaborationRevisionPublicationSuppressed(false);
        document.finishCollaborationCommitNotificationBarrier(false);
    }
};

}  // namespace App::Internal

namespace
{

constexpr std::string_view TestOperationType = "App.Test.SetLabel";
constexpr std::string_view DetachedTestOperationType = "App.Test.DetachedSetLabel";

std::mutex InstrumentationMutex;
std::vector<std::thread::id> ApplyThreads;

class TestSetLabelOperation final: public CollaborativeOperation
{
public:
    TestSetLabelOperation(std::string objectName,
                          std::string objectIdentity,
                          std::string value,
                          std::string mode,
                          std::string type = std::string(TestOperationType))
        : _objectName(std::move(objectName))
        , _objectIdentity(std::move(objectIdentity))
        , _value(std::move(value))
        , _mode(std::move(mode))
        , _type(std::move(type))
    {}

    std::string_view typeId() const noexcept override
    {
        return _type;
    }

    void apply(Document& document) const override
    {
        if (_mode == "empty-publication") {
            return;
        }
        auto* object = document.getObject(_objectName.c_str());
        if (!object || document.collaborationObjectIdentity(*object) != _objectIdentity) {
            throw std::runtime_error("test target became stale");
        }
        if (_mode == "structural-add") {
            static_cast<void>(document.addObject<FeatureTest>("Transient"));
            return;
        }
        if (_mode == "structural-remove") {
            document.removeObject(_objectName.c_str());
            return;
        }
        if (_mode == "schema-add") {
            static_cast<void>(object->addDynamicProperty("App::PropertyString", "Transient"));
            return;
        }
        if (_mode == "document-schema-add") {
            static_cast<void>(document.addDynamicProperty("App::PropertyString",
                                                          "TransientDocumentProperty"));
            return;
        }
        if (_mode == "clear-document") {
            document.clearDocument();
            return;
        }
        if (_mode == "recompute-failure") {
            auto* feature = dynamic_cast<FeatureTest*>(object);
            if (!feature) {
                throw std::runtime_error("recompute-failure target is not FeatureTest");
            }
            feature->ExceptionType.setValue(1);
            return;
        }
        if (_mode == "record-thread") {
            std::lock_guard lock(InstrumentationMutex);
            ApplyThreads.push_back(std::this_thread::get_id());
        }
        object->Label.setValue(_value);
        if (_mode == "transaction-open") {
            static_cast<void>(document.openTransaction("nested public transaction"));
        }
        if (_mode == "transaction-active") {
            static_cast<void>(document.setActiveTransaction(
                TransactionName {.name = "nested active transaction", .temporary = false}));
        }
        if (_mode == "transaction-rename") {
            document.renameTransaction("renamed prepared transaction",
                                       document.getBookedTransactionID());
        }
        if (_mode == "transaction-commit") {
            document.commitTransaction();
        }
        if (_mode == "transaction-abort") {
            document.abortTransaction();
        }
        if (_mode == "transaction-undo") {
            static_cast<void>(document.undo());
        }
        if (_mode == "transaction-redo") {
            static_cast<void>(document.redo());
        }
        if (_mode == "transaction-clear-undos") {
            document.clearUndos();
        }
        if (_mode == "transaction-lock") {
            document.lockTransaction();
        }
        if (_mode == "transaction-unlock") {
            document.unlockTransaction();
        }
        if (_mode == "transaction-undo-limit") {
            document.setUndoLimit(0);
        }
        if (_mode == "transaction-stack-limit") {
            document.setMaxUndoStackSize(0);
        }
        if (_mode == "transaction-mode") {
            document.setTransactionMode(0);
        }
        if (_mode == "reentrant-snapshot") {
            const auto nested =
                document.collaborationService().beginEditSession("reentrant snapshot");
            static_cast<void>(document.collaborationService().snapshotForEdit(
                nested.sessionId(), {DocumentRevisionKey::objectModel(_objectName)}));
        }
        if (_mode == "reentrant-prepare") {
            const auto nested =
                document.collaborationService().beginEditSession("reentrant preparation");
            CollaborativeOperationIntent nestedIntent;
            nestedIntent.operationType = std::string(TestOperationType);
            nestedIntent.arguments = {{"object", _objectName}, {"value", "Nested"}};
            static_cast<void>(document.collaborationService().prepareEdit(
                nested.sessionId(), "nested-preparation", nestedIntent, "reentrant-test"));
        }
        if (_mode == "apply-failure") {
            throw std::runtime_error("injected apply failure");
        }
    }

    CollaborativePostconditionResult checkPostcondition(const Document& document) const override
    {
        if (_mode == "postcondition-failure") {
            return {false, "injected postcondition failure"};
        }
        if (_mode == "empty-publication"
            || _mode == "structural-add" || _mode == "structural-remove"
            || _mode == "schema-add"
            || _mode == "document-schema-add"
            || _mode == "clear-document"
            || _mode == "recompute-failure") {
            return {true, {}};
        }
        const auto* object = document.getObject(_objectName.c_str());
        return {object && document.collaborationObjectIdentity(*object) == _objectIdentity
                    && object->Label.getStrValue() == _value,
                "test label must equal prepared value"};
    }

private:
    const std::string _objectName;
    const std::string _objectIdentity;
    const std::string _value;
    const std::string _mode;
    const std::string _type;
};

class HookBarrier
{
public:
    HookBarrier()
    {
        Active = this;
    }

    ~HookBarrier()
    {
        release();
        Active = nullptr;
    }

    static void invoke()
    {
        std::unique_lock lock(Active->_mutex);
        Active->_entered = true;
        Active->_changed.notify_all();
        Active->_changed.wait(lock, [] { return Active->_released; });
    }

    static void releaseActive()
    {
        if (Active) {
            Active->release();
        }
    }

    bool waitUntilEntered(std::chrono::milliseconds timeout = std::chrono::seconds(2))
    {
        std::unique_lock lock(_mutex);
        return _changed.wait_for(lock, tests::scaledTimeout(timeout), [&] { return _entered; });
    }

    void release()
    {
        {
            std::lock_guard lock(_mutex);
            _released = true;
        }
        _changed.notify_all();
    }

    void reset()
    {
        std::lock_guard lock(_mutex);
        _entered = false;
        _released = false;
    }

private:
    static inline HookBarrier* Active {nullptr};
    std::mutex _mutex;
    std::condition_variable _changed;
    bool _entered {false};
    bool _released {false};
};

class CountedHookBarrier
{
public:
    explicit CountedHookBarrier(std::size_t expected)
        : _expected(expected)
    {
        Active = this;
    }

    ~CountedHookBarrier()
    {
        release();
        Active = nullptr;
    }

    static void invoke()
    {
        std::unique_lock lock(Active->_mutex);
        ++Active->_entered;
        Active->_changed.notify_all();
        Active->_changed.wait(lock, [] { return Active->_released; });
    }

    bool waitUntilExpected(std::chrono::milliseconds timeout = std::chrono::seconds(2))
    {
        std::unique_lock lock(_mutex);
        return _changed.wait_for(lock, tests::scaledTimeout(timeout), [&] {
            return _entered >= _expected;
        });
    }

    void release()
    {
        {
            std::lock_guard lock(_mutex);
            _released = true;
        }
        _changed.notify_all();
    }

private:
    static inline CountedHookBarrier* Active {nullptr};
    const std::size_t _expected;
    std::mutex _mutex;
    std::condition_variable _changed;
    std::size_t _entered {0};
    bool _released {false};
};

void ensureTestAdapterRegistered()
{
    static std::once_flag once;
    std::call_once(once, [] {
        Internal::CollaborativeOperationRegistrar::registerAdapter(
            std::string(TestOperationType),
            [](const Document& document, const CollaborativeOperationIntent& intent) {
                const auto objectName = intent.arguments.at("object");
                const auto value = intent.arguments.at("value");
                const auto mode = intent.arguments.contains("mode")
                    ? intent.arguments.at("mode")
                    : std::string {};
                const auto* object = document.getObject(objectName.c_str());
                if (!object) {
                    throw std::invalid_argument("test target does not exist");
                }
                const std::string stableIdentity =
                    document.collaborationObjectIdentity(*object);
                if (mode == "empty-publication") {
                    return CollaborativeOperationPreparation {
                        {},
                        {},
                        {},
                        std::make_unique<const TestSetLabelOperation>(
                            objectName,
                            stableIdentity,
                            value,
                            mode)};
                }
                const auto existence = DocumentRevisionKey::objectExistence(objectName);
                const auto model = DocumentRevisionKey::objectModel(objectName);
                const auto structure = DocumentRevisionKey::objectStructure(objectName);
                return CollaborativeOperationPreparation {
                    {existence, model, structure, DocumentRevisionKey::unknownModelMutation()},
                    {model},
                    {{model, stableIdentity}},
                    std::make_unique<const TestSetLabelOperation>(objectName,
                                                                  stableIdentity,
                                                                  value,
                                                                   mode)};
            });
        Internal::CollaborativeOperationRegistrar::registerAdapter(
            std::string(DetachedTestOperationType),
            [](const Document& document, const CollaborativeOperationIntent& intent) {
                const auto objectName = intent.arguments.at("object");
                const auto value = intent.arguments.at("value");
                const auto* object = document.getObject(objectName.c_str());
                if (!object) {
                    throw std::invalid_argument("detached test target does not exist");
                }
                const std::string stableIdentity =
                    document.collaborationObjectIdentity(*object);
                const auto existence = DocumentRevisionKey::objectExistence(objectName);
                const auto model = DocumentRevisionKey::objectModel(objectName);
                const auto structure = DocumentRevisionKey::objectStructure(objectName);
                CollaborativeOperationPreparation::DetachedTask task =
                    [objectName,
                     stableIdentity,
                     value](std::stop_token stopToken) {
                        if (stopToken.stop_requested()) {
                            throw std::runtime_error("detached test operation cancelled");
                        }
                        return std::make_unique<const TestSetLabelOperation>(
                            objectName,
                            stableIdentity,
                            value,
                            std::string {},
                            std::string(DetachedTestOperationType));
                    };
                return CollaborativeOperationPreparation {
                    {existence,
                     model,
                     structure,
                     DocumentRevisionKey::unknownModelMutation()},
                    {model},
                    {{model, stableIdentity}},
                    std::move(task)};
            });
    });
}

CollaborativeOperationIntent intent(std::string value,
                                    std::string mode = {},
                                    std::string objectName = "Target")
{
    CollaborativeOperationIntent result;
    result.operationType = TestOperationType;
    result.arguments = {{"object", std::move(objectName)}, {"value", std::move(value)}};
    if (!mode.empty()) {
        result.arguments.emplace("mode", std::move(mode));
    }
    return result;
}

CollaborativeOperationIntent detachedIntent(std::string value)
{
    CollaborativeOperationIntent result;
    result.operationType = DetachedTestOperationType;
    result.arguments = {{"object", "Target"}, {"value", std::move(value)}};
    return result;
}

class BlockingTestDispatcher
{
public:
    BlockingTestDispatcher()
        : _owner(std::this_thread::get_id())
    {
        Active = this;
        MainThreadSignalConfig::setHooks(&isOwnerThread, &invoke);
    }

    ~BlockingTestDispatcher()
    {
        MainThreadSignalConfig::setHooks(nullptr, nullptr);
        Active = nullptr;
    }

    BlockingTestDispatcher(const BlockingTestDispatcher&) = delete;
    BlockingTestDispatcher& operator=(const BlockingTestDispatcher&) = delete;

    void runOne()
    {
        std::shared_ptr<Task> task;
        {
            std::unique_lock lock(_mutex);
            _changed.wait(lock, [&] { return !_tasks.empty(); });
            task = std::move(_tasks.front());
            _tasks.pop_front();
        }
        task->callback();
        {
            std::lock_guard lock(task->mutex);
            task->done = true;
        }
        task->changed.notify_all();
    }

    [[nodiscard]] bool waitUntilQueued(
        std::chrono::milliseconds timeout = std::chrono::seconds(5))
    {
        std::unique_lock lock(_mutex);
        return _changed.wait_for(lock, tests::scaledTimeout(timeout), [&] {
            return !_tasks.empty();
        });
    }

private:
    struct Task
    {
        std::function<void()> callback;
        std::mutex mutex;
        std::condition_variable changed;
        bool done {false};
    };

    static bool isOwnerThread()
    {
        return Active && std::this_thread::get_id() == Active->_owner;
    }

    static void invoke(std::function<void()>&& callback, bool blocking)
    {
        if (!Active || isOwnerThread()) {
            callback();
            return;
        }
        auto task = std::make_shared<Task>();
        task->callback = std::move(callback);
        {
            std::lock_guard lock(Active->_mutex);
            Active->_tasks.push_back(task);
        }
        Active->_changed.notify_one();
        if (blocking) {
            std::unique_lock lock(task->mutex);
            task->changed.wait(lock, [&] { return task->done; });
        }
    }

    static inline BlockingTestDispatcher* Active {nullptr};
    const std::thread::id _owner;
    std::mutex _mutex;
    std::condition_variable _changed;
    std::deque<std::shared_ptr<Task>> _tasks;
};

class DocumentCollaborationServiceTest: public ::testing::Test
{
protected:
    static void SetUpTestSuite()
    {
        tests::initApplication();
        ensureTestAdapterRegistered();
    }

    void SetUp() override
    {
        _documentName = App::GetApplication().getUniqueDocumentName("collaborationService");
        _document = App::GetApplication().newDocument(_documentName.c_str(), "Service test");
        _target = _document->addObject<FeatureTest>("Target");
        _target->Label.setValue("Before");
        _document->recompute();
        _session = _document->collaborationService().beginEditSession("actor-a");
    }

    void TearDown() override
    {
        Internal::DocumentCommitCoordinatorTestAccess::setPostReservationHook(nullptr);
        App::GetApplication().closeDocument(_documentName.c_str());
    }

    PreparedEdit prepare(std::string operationId,
                         std::string value,
                         std::string mode = {},
                         std::string objectName = "Target")
    {
        return _document->collaborationService().prepareEdit(_session.sessionId(),
                                                             std::move(operationId),
                                                             intent(std::move(value),
                                                                    std::move(mode),
                                                                    std::move(objectName)),
                                                             "native-test");
    }

    Document* _document {nullptr};
    DocumentObject* _target {nullptr};
    EditSession _session {"placeholder", "placeholder", 1};
    std::string _documentName;
};

class DeferredCompatibilityAdmissionTest:
    public DocumentCollaborationServiceTest,
    public ::testing::WithParamInterface<CollaborationCompatibilityRecomputePolicy>
{};

}  // namespace

namespace
{

// Pause after the document mutex is released, immediately before the refresh wait.
class CompatibilityWaitLatch
{
public:
    CompatibilityWaitLatch()
        : entered(enteredPromise.get_future())
        , resume(resumePromise.get_future().share())
    {
        active = this;
        Internal::DocumentCommitCoordinatorTestAccess::setCompatibilityWaitHook([] {
            active->enteredPromise.set_value();
            active->resume.wait();
        });
    }

    ~CompatibilityWaitLatch()
    {
        Internal::DocumentCommitCoordinatorTestAccess::setCompatibilityWaitHook(nullptr);
        active = nullptr;
    }

    void release()
    {
        resumePromise.set_value();
    }

private:
    std::promise<void> enteredPromise;
    std::promise<void> resumePromise;

public:
    std::future<void> entered;

private:
    std::shared_future<void> resume;
    inline static CompatibilityWaitLatch* active {};
};

}  // namespace

static_assert(!std::is_constructible_v<DocumentCollaborationService, Document&>);
static_assert(!std::is_copy_constructible_v<DocumentCollaborationService>);

#if defined(FREECAD_DOCUMENTFILEWRITER_TEST_API)
TEST_F(DocumentCollaborationServiceTest, registeredOwnerLaneProducesValueOnlyObjectIdentity)
{
    using ServiceAccess = Internal::DocumentCollaborationServiceTestAccess;
    using LookupAccess = Internal::DocumentStructuralCompatibilityTestAccess;
    using Status = LookupAccess::LookupSnapshot::Status;
    auto lane = _document->executionLane()->shared_from_this();
    const auto identity = _document->collaborationIdentity();
    std::weak_ptr<Internal::CollaborationServiceLifetimeGate> gate =
        ServiceAccess::lifetimeGate(_document->collaborationService());

    // Only the registered lane, weak gate, identity and persistent name cross
    // into the producer. Any object pointer remains inside admitted owner work.
    const auto lookup = [lane, gate, identity](std::string name) {
        return lane->postToOwner([gate, identity, name = std::move(name)] {
            auto pin = ServiceAccess::pinRegisteredGate(gate.lock());
            if (!pin) {
                LookupAccess::LookupSnapshot refused;
                refused.status = Status::StaleDocument;
                return refused;
            }
            return LookupAccess::lookupPinnedOwner(*pin.document(), identity, name);
        });
    };
    auto first = lookup("Target").get();
    ASSERT_EQ(first.status, Status::Found);
    EXPECT_EQ(first.document, identity);
    EXPECT_NE(first.objectId, 0);
    EXPECT_NE(first.attachmentId, 0u);
    EXPECT_FALSE(first.token.expired());
    EXPECT_EQ(lookup("Missing").get().status, Status::Missing);

    // The persistent name resolves to a new incarnation after ordinary removal
    // and replacement; an old attachment identity must not follow it.
    const auto replaced = lane->dispatchToOwner([this] {
        _document->removeObject("Target");
        return _document->addObject<FeatureTest>("Target") != nullptr;
    });
    ASSERT_TRUE(replaced);
    _target = nullptr;
    const auto second = lookup("Target").get();
    ASSERT_EQ(second.status, Status::Found);
    EXPECT_NE(first.attachmentId, second.attachmentId);
    EXPECT_EQ(second.document, identity);
}

TEST_F(DocumentCollaborationServiceTest, localXLinkRetainsTargetInDocumentWithoutLane)
{
    auto document = std::unique_ptr<Document, void (*)(Document*)>(
        Internal::DocumentStructuralCompatibilityTestAccess::createDocument("RawLocalXLink", "Raw"),
        [](Document* raw) {
            Internal::DocumentCollaborationServiceTestAccess::unregisterDocumentLifetime(*raw);
            Internal::DocumentStructuralCompatibilityTestAccess::destroyDocument(*raw);
        });
    ASSERT_EQ(document->executionLane(), nullptr);
    auto* target = document->addObject<FeatureTest>("Target");
    auto* owner = document->addObject<FeatureTest>("Owner");
    ASSERT_NE(target, nullptr);
    ASSERT_NE(owner, nullptr);
    auto* link = dynamic_cast<PropertyXLink*>(
        owner->addDynamicProperty("App::PropertyXLink", "LocalLink"));
    ASSERT_NE(link, nullptr);

    bool retainedDuringNotification = false;
    fastsignals::scoped_connection observer = owner->signalBeforeChange.connect(
        [&](const DocumentObject&, const Property& property) {
            if (&property == link) {
                retainedDuringNotification = document->collaborationService().closeAdmissionActive();
            }
        });
    link->setValue(target, "Face1");

    EXPECT_EQ(link->getValue(), target);
    EXPECT_STREQ(link->getSubName(), "Face1");
    EXPECT_TRUE(retainedDuringNotification);
    EXPECT_FALSE(document->collaborationService().closeAdmissionActive());
}

TEST_F(DocumentCollaborationServiceTest, expressionVisitReachesOwnerInDocumentWithoutLane)
{
    struct RelabelCounter final: public NumberExpression
    {
        RelabelCounter(const DocumentObject* owner, int& calls)
            : NumberExpression(owner, Base::Quantity(1.0))
            , calls(calls)
        {}
        Expression* _copy() const override
        {
            return new RelabelCounter(getOwner(), calls);
        }
        bool _relabeledDocument(const std::string& oldName, const std::string& newName,
                                ExpressionVisitor& visitor) override
        {
            ++calls;
            return NumberExpression::_relabeledDocument(oldName, newName, visitor);
        }
        int& calls;
    };
    auto document = std::unique_ptr<Document, void (*)(Document*)>(
        Internal::DocumentStructuralCompatibilityTestAccess::createDocument("RawExprVisit", "Raw"),
        [](Document* raw) {
            Internal::DocumentCollaborationServiceTestAccess::unregisterDocumentLifetime(*raw);
            Internal::DocumentStructuralCompatibilityTestAccess::destroyDocument(*raw);
        });
    ASSERT_EQ(document->executionLane(), nullptr);
    auto* owner = document->addObject<FeatureTest>("Owner");
    ASSERT_NE(owner, nullptr);
    int calls = 0;
    // Expressions resolve their owner through the application, which a raw
    // document is not part of: bring the expression in by Paste.
    auto& application = GetApplication();
    const auto sourceName = application.getUniqueDocumentName("ExprVisitSource");
    auto* source = application.newDocument(sourceName.c_str());
    const auto closeSource = qScopeGuard([&] { application.closeDocument(sourceName.c_str()); });
    auto* sourceObject = source->addObject<FeatureTest>("Source");
    sourceObject->setExpression(ObjectIdentifier::parse(sourceObject, "Float"),
                                std::make_shared<RelabelCounter>(sourceObject, calls));
    owner->ExpressionEngine.Paste(sourceObject->ExpressionEngine);
    // The attachment has no lifetime gate: the visit still reaches the engine.
    // One call for the source object, one for the pasted copy on the raw owner.
    document->Label.setValue("RawRelabelled");
    EXPECT_EQ(calls, 2);
}

TEST_F(DocumentCollaborationServiceTest, pythonRecomputeFacadeWithoutLaneKeepsLegacyType)
{
    auto document = std::unique_ptr<Document, void (*)(Document*)>(
        Internal::DocumentStructuralCompatibilityTestAccess::createDocument("RawRecompute532", "Raw"),
        [](Document* raw) {
            Internal::DocumentCollaborationServiceTestAccess::unregisterDocumentLifetime(*raw);
            Internal::DocumentStructuralCompatibilityTestAccess::destroyDocument(*raw);
        });
    ASSERT_EQ(document->executionLane(), nullptr);
    Base::PyGILStateLocker gil;
    PyObject* pythonDocument = document->getPyObject();
    ASSERT_NE(pythonDocument, nullptr);
    PyObject* handle = PyObject_CallMethod(pythonDocument, "recomputeAsync", nullptr);
    ASSERT_NE(handle, nullptr);
    PyObject* module = PyImport_ImportModule("FreeCAD");
    ASSERT_NE(module, nullptr);
    PyObject* type = PyObject_GetAttrString(module, "RecomputeHandle");
    ASSERT_NE(type, nullptr);
    EXPECT_EQ(PyObject_IsInstance(handle, type), 1);
    PyObject* id = PyObject_CallMethod(handle, "id", nullptr);
    ASSERT_NE(id, nullptr);
    EXPECT_NE(PyLong_AsUnsignedLongLong(id), 0ULL);
    PyObject* status = PyObject_CallMethod(handle, "status", nullptr);
    ASSERT_NE(status, nullptr);
    EXPECT_TRUE(PyDict_Check(status));
    EXPECT_NE(PyDict_GetItemString(status, "features"), nullptr);
    EXPECT_EQ(PyDict_GetItemString(status, "recompute"), nullptr);
    Py_DECREF(status);
    Py_DECREF(id);
    Py_DECREF(type);
    Py_DECREF(module);
    Py_DECREF(handle);
    Py_DECREF(pythonDocument);
}

TEST_F(DocumentCollaborationServiceTest, xlinkReaderRefusesRemovalClearAndRestoreUntilReleased)
{
    tests::TempDirectory files {"fc_xlink_transition"};
    const auto path = Base::FileInfo::pathToString(files.path() / "Target.FCStd");
    ASSERT_TRUE(_document->saveAs(path.c_str()));
    _target->Label.setValue("Unsaved");

    {
        // Hold the same object read guard used during foreign dependency planning.
        const auto read = Internal::DocumentStructuralCompatibilityTestAccess::readXLinkObject(
            *_document, "Target");
        ASSERT_TRUE(read);
        const auto refusesWith = [](const char* message) {
            return testing::Throws<Base::RuntimeError>(
                testing::Property(&Base::Exception::what, testing::StrEq(message)));
        };
        const char* documentInUse = "Document objects are in use by an external link";
        ASSERT_THAT([&] { _document->removeObject("Target"); },
                    refusesWith("Object is in use by an external link"));
        ASSERT_THAT([&] { _document->clearDocument(); }, refusesWith(documentInUse));
        ASSERT_THAT([&] { _document->restore(path.c_str()); }, refusesWith(documentInUse));
        ASSERT_EQ(_document->getObject("Target"), _target);
        EXPECT_STREQ(_target->Label.getValue(), "Unsaved");
    }

    ASSERT_NO_THROW(_document->removeObject("Target"));
    EXPECT_EQ(_document->getObject("Target"), nullptr);
    ASSERT_NO_THROW(_document->restore(path.c_str()));
    const auto* restored = _document->getObject("Target");
    ASSERT_NE(restored, nullptr);
    EXPECT_STREQ(restored->Label.getValue(), "Before");
    ASSERT_NO_THROW(_document->clearDocument());
    EXPECT_TRUE(_document->getObjects().empty());
}

TEST_F(DocumentCollaborationServiceTest, filenameXLinkResolvesAfterPasteAndReopeningOwner)
{
    tests::TempDirectory files {"fc_xlink_resolution"};
    const auto targetPath = Base::FileInfo::pathToString(files.path() / "Target.FCStd");
    const auto ownerPath = Base::FileInfo::pathToString(files.path() / "Owner.FCStd");
    ASSERT_TRUE(_document->saveAs(targetPath.c_str()));

    const auto ownerName = GetApplication().getUniqueDocumentName("xlinkIntentOwner");
    auto* ownerDocument = GetApplication().newDocument(ownerName.c_str(), "XLink intent");
    ASSERT_NE(ownerDocument, nullptr);
    struct CloseOwner {
        std::string name;
        ~CloseOwner()
        {
            if (GetApplication().getDocument(name.c_str())) {
                GetApplication().closeDocument(name.c_str());
            }
        }
    } closeOwner {ownerName};

    auto* owner = ownerDocument->addObject<FeatureTest>("Owner");
    ASSERT_NE(owner, nullptr);
    ASSERT_TRUE(ownerDocument->saveAs(ownerPath.c_str()));
    auto* link = dynamic_cast<PropertyXLink*>(
        owner->addDynamicProperty("App::PropertyXLink", "TargetReference"));
    ASSERT_NE(link, nullptr);
    const auto linkedTargets = [](const PropertyXLink& property) {
        std::vector<DocumentObject*> targets;
        property.getLinks(targets);
        return targets;
    };

    const auto gate =
        Internal::DocumentCollaborationServiceTestAccess::lifetimeGate(_document->collaborationService());
    ASSERT_TRUE(gate);
    const auto assignWithAdmission = [&](auto assign) {
        bool admittedBefore = false;
        bool admittedAfter = false;
        const auto admitted = [&] {
            bool documentAdmitted;
            {
                std::lock_guard lock(gate->mutex);
                documentAdmitted = gate->accessOwners.contains(std::this_thread::get_id());
            }
            return documentAdmitted
                && Internal::DocumentStructuralCompatibilityTestAccess::hasXLinkReader(*_target);
        };
        const fastsignals::scoped_connection before =
            ownerDocument->signalBeforeChangeObject.connect(
                [&](const DocumentObject&, const Property& property) {
                    if (&property == link) {
                        admittedBefore = admitted();
                    }
                });
        const fastsignals::scoped_connection after =
            ownerDocument->signalChangedObject.connect(
                [&](const DocumentObject&, const Property& property) {
                    if (&property == link) {
                        admittedAfter = admitted();
                    }
                });
        assign();
        EXPECT_TRUE(admittedBefore);
        EXPECT_TRUE(admittedAfter);
        EXPECT_FALSE(Internal::DocumentStructuralCompatibilityTestAccess::hasXLinkReader(*_target));
    };

    assignWithAdmission([&] { link->setValue(_target); });
    ASSERT_EQ(link->getValue(), _target);
    EXPECT_EQ(link->getDocument(), _document);
    EXPECT_EQ(linkedTargets(*link), std::vector<DocumentObject*> {_target});
    link->resetLink();
    EXPECT_TRUE(linkedTargets(*link).empty());

    // Filename resolution follows the current path even before a save publishes it.
    const auto stagedPath = Base::FileInfo::pathToString(files.path() / "StagedTarget.FCStd");
    const std::unique_ptr<Property> savedPath(_document->FileName.Copy());
    _document->FileName.setValue(stagedPath);
    assignWithAdmission([&] { link->setValue(std::string(stagedPath), std::string("Target"), {}); });
    EXPECT_EQ(link->getValue(), _target);
    EXPECT_EQ(link->getDocument(), _document);
    link->resetLink();
    link->setValue(std::string(stagedPath), std::string("Missing"), {});
    EXPECT_EQ(link->getValue(), nullptr);
    EXPECT_TRUE(linkedTargets(*link).empty());
    EXPECT_STREQ(link->getObjectName(), "Missing");
    EXPECT_EQ(link->getDocument(), _document);
    link->resetLink();
    _document->FileName.Paste(*savedPath);

    link->setValue(std::string(targetPath), std::string("Target"), {});
    ASSERT_EQ(link->getValue(), _target);
    std::unique_ptr<Property> intent(link->Copy());
    ASSERT_NE(intent, nullptr);
    link->resetLink();
    EXPECT_EQ(link->getValue(), nullptr);
    link->Paste(*intent);
    intent.reset();
    ASSERT_EQ(link->getValue(), _target);
    ASSERT_TRUE(ownerDocument->save());
    ASSERT_TRUE(GetApplication().closeDocument(ownerName.c_str()));
    auto* reopened = GetApplication().openDocument(ownerPath.c_str());
    ASSERT_NE(reopened, nullptr);
    closeOwner.name = reopened->getName();
    auto* restoredOwner = reopened->getObject("Owner");
    ASSERT_NE(restoredOwner, nullptr);
    auto* restoredLink = dynamic_cast<PropertyXLink*>(restoredOwner->getPropertyByName("TargetReference"));
    ASSERT_NE(restoredLink, nullptr);
    EXPECT_EQ(restoredLink->getValue(), _target);
    EXPECT_EQ(linkedTargets(*restoredLink), std::vector<DocumentObject*> {_target});
}

TEST_F(DocumentCollaborationServiceTest, lifetimeGateMetadataTracksDocumentLabel)
{
    const auto gate = Internal::DocumentCollaborationServiceTestAccess::lifetimeGate(
        _document->collaborationService());
    ASSERT_TRUE(gate);
    const auto metadata = gate->fileNameState;
    ASSERT_TRUE(metadata);
    EXPECT_EQ(metadata->documentName, _documentName);
    EXPECT_EQ(metadata->labelSnapshot(), "Service test");

    _document->Label.setValue("Renamed service document");
    EXPECT_EQ(metadata->documentName, _documentName);
    EXPECT_EQ(metadata->labelSnapshot(), "Renamed service document");
}

#if defined(FREECAD_DOCUMENTFILEWRITER_TEST_API)
namespace
{
Document* pathCacheSaveDocument = nullptr;
std::string pathCacheSavePath;
bool pathCacheSaveSucceeded = false;

void saveDuringPathCacheRebuild()
{
    Internal::setDocumentPathCacheTestHook(nullptr);
    pathCacheSaveSucceeded = pathCacheSaveDocument->saveAs(pathCacheSavePath.c_str());
}
}

TEST_F(DocumentCollaborationServiceTest, pathCacheDiscardsSnapshotInvalidatedBySaveAs)
{
    tests::TempDirectory files {"fc_path_cache_save"};
    const auto oldPath = Base::FileInfo::pathToString(files.path() / "Old.FCStd");
    const auto newPath = Base::FileInfo::pathToString(files.path() / "New.FCStd");
    ASSERT_TRUE(_document->saveAs(oldPath.c_str()));
    pathCacheSaveDocument = _document;
    pathCacheSavePath = newPath;
    pathCacheSaveSucceeded = false;
    const Base::ScopeGuard reset([] {
        Internal::setDocumentPathCacheTestHook(nullptr);
        pathCacheSaveDocument = nullptr;
        pathCacheSavePath.clear();
    });
    Internal::setDocumentPathCacheTestHook(saveDuringPathCacheRebuild);
    auto& app = GetApplication();
    using Mode = Application::PathMatchMode;
    static_cast<void>(app.getDocumentByPath(oldPath.c_str(), Mode::MatchAbsolute));
    ASSERT_TRUE(pathCacheSaveSucceeded);
    EXPECT_EQ(app.getDocumentByPath(newPath.c_str(), Mode::MatchAbsolute), _document);
    EXPECT_EQ(app.getDocumentByPath(oldPath.c_str(), Mode::MatchAbsolute), nullptr);
}
#endif

TEST_F(DocumentCollaborationServiceTest, failedSaveAsInvalidatesPathCacheAndCloseLeavesNoDanglingEntry)
{
    tests::TempDirectory files {"fc_failed_saveas_path_cache"};
    const auto oldPath = Base::FileInfo::pathToString(files.path() / "Old.FCStd");
    const auto blockerPath = Base::FileInfo::pathToString(files.path() / "blocker.FCStd");
    const auto newPath = Base::FileInfo::pathToString(files.path() / "blocker.FCStd" / "New.FCStd");
    const auto otherPath = Base::FileInfo::pathToString(files.path() / "Other.FCStd");
    ASSERT_TRUE(_document->saveAs(oldPath.c_str()));

    auto& app = GetApplication();
    using Mode = Application::PathMatchMode;
    const auto otherName = app.getUniqueDocumentName("PathCacheOther");
    auto* other = app.newDocument(otherName.c_str());
    ASSERT_NE(other, nullptr);
    const Base::ScopeGuard closeOther([&] { app.closeDocument(otherName.c_str()); });
    ASSERT_TRUE(other->saveAs(blockerPath.c_str()));
    ASSERT_TRUE(other->saveAs(otherPath.c_str()));

    bool observerCalled = false;
    Document* observerLookup = nullptr;
    const fastsignals::scoped_connection startSave = app.signalStartSaveDocument.connect(
        [&](const Document& doc, const std::string&) {
            if (&doc == _document) {
                observerCalled = true;
                observerLookup = app.getDocumentByPath(newPath.c_str(), Mode::MatchAbsolute);
            }
        });

    EXPECT_THROW(static_cast<void>(_document->saveAs(newPath.c_str())), std::exception);
    ASSERT_TRUE(observerCalled);
    EXPECT_EQ(observerLookup, _document);
    EXPECT_EQ(_document->FileName.getStrValue(), oldPath);
    EXPECT_EQ(app.getDocumentByPath(newPath.c_str(), Mode::MatchAbsolute), nullptr);
    EXPECT_EQ(app.getDocumentByPath(oldPath.c_str(), Mode::MatchAbsolute), _document);
    EXPECT_EQ(app.getDocumentByPath(otherPath.c_str(), Mode::MatchAbsolute), other);

    ASSERT_TRUE(app.closeDocument(_documentName.c_str()));
    EXPECT_EQ(app.getDocumentByPath(newPath.c_str(), Mode::MatchAbsolute), nullptr);
    EXPECT_EQ(app.getDocumentByPath(oldPath.c_str(), Mode::MatchAbsolute), nullptr);
    EXPECT_EQ(app.getDocumentByPath(otherPath.c_str(), Mode::MatchAbsolute), other);
}

TEST_F(DocumentCollaborationServiceTest, failedSaveAsWithOutcomeFromUnsavedDocumentInvalidatesPathCache)
{
    tests::TempDirectory files {"fc_failed_saveas_outcome_cache"};
    const auto existingPath = Base::FileInfo::pathToString(files.path() / "Existing.FCStd");
    const auto otherPath = Base::FileInfo::pathToString(files.path() / "Other.FCStd");

    auto& app = GetApplication();
    using Mode = Application::PathMatchMode;
    const auto otherName = app.getUniqueDocumentName("PathCacheExisting");
    auto* other = app.newDocument(otherName.c_str());
    ASSERT_NE(other, nullptr);
    const Base::ScopeGuard closeOther([&] { app.closeDocument(otherName.c_str()); });
    ASSERT_TRUE(other->saveAs(existingPath.c_str()));
    ASSERT_TRUE(other->saveAs(otherPath.c_str()));

    ASSERT_TRUE(_document->FileName.getStrValue().empty());
    bool observerCalled = false;
    Document* observerLookup = nullptr;
    const fastsignals::scoped_connection startSave = app.signalStartSaveDocument.connect(
        [&](const Document& doc, const std::string&) {
            if (&doc == _document) {
                observerCalled = true;
                observerLookup = app.getDocumentByPath(existingPath.c_str(), Mode::MatchAbsolute);
            }
        });

    const auto outcome = _document->saveAsWithOutcome(existingPath.c_str(), false);
    ASSERT_TRUE(observerCalled);
    EXPECT_EQ(observerLookup, _document);
    EXPECT_FALSE(outcome.succeeded());
    EXPECT_EQ(outcome.errorCode, "DESTINATION_EXISTS");
    EXPECT_TRUE(_document->FileName.getStrValue().empty());
    EXPECT_EQ(app.getDocumentByPath(existingPath.c_str(), Mode::MatchAbsolute), nullptr);

    ASSERT_TRUE(app.closeDocument(_documentName.c_str()));
    EXPECT_EQ(app.getDocumentByPath(existingPath.c_str(), Mode::MatchAbsolute), nullptr);
    EXPECT_EQ(app.getDocumentByPath(otherPath.c_str(), Mode::MatchAbsolute), other);
}

TEST_F(DocumentCollaborationServiceTest, directFileNameChangeAndCloseKeepPathCacheConsistent)
{
    tests::TempDirectory files {"fc_direct_filename_cache"};
    const auto pathA = Base::FileInfo::pathToString(files.path() / "PathA.FCStd");
    const auto pathB = Base::FileInfo::pathToString(files.path() / "PathB.FCStd");
    const auto sharedPath = Base::FileInfo::pathToString(files.path() / "Shared.FCStd");
    const auto otherPath = Base::FileInfo::pathToString(files.path() / "Other.FCStd");
    ASSERT_TRUE(_document->saveAs(pathA.c_str()));

    auto& app = GetApplication();
    using Mode = Application::PathMatchMode;
    ASSERT_EQ(app.getDocumentByPath(pathA.c_str(), Mode::MatchAbsolute), _document);

    _document->FileName.setValue(pathB);
    EXPECT_EQ(app.getDocumentByPath(pathA.c_str(), Mode::MatchAbsolute), nullptr);
    EXPECT_EQ(app.getDocumentByPath(pathB.c_str(), Mode::MatchAbsolute), _document);

    const auto nameA = app.getUniqueDocumentName("PathCacheCloseA");
    const auto nameB = app.getUniqueDocumentName("PathCacheCloseB");
    const auto nameC = app.getUniqueDocumentName("PathCacheCloseC");
    ASSERT_LT(nameA, nameB);
    auto* docA = app.newDocument(nameA.c_str());
    auto* docB = app.newDocument(nameB.c_str());
    auto* docC = app.newDocument(nameC.c_str());
    ASSERT_NE(docA, nullptr);
    ASSERT_NE(docB, nullptr);
    ASSERT_NE(docC, nullptr);
    const Base::ScopeGuard closeDocs([&] {
        app.closeDocument(nameA.c_str());
        app.closeDocument(nameB.c_str());
        app.closeDocument(nameC.c_str());
    });

    docA->FileName.setValue(sharedPath);
    docB->FileName.setValue(sharedPath);
    docC->FileName.setValue(otherPath);
    ASSERT_EQ(app.getDocumentByPath(sharedPath.c_str(), Mode::MatchAbsolute), docB);

    ASSERT_TRUE(app.closeDocument(nameA.c_str()));
    EXPECT_EQ(app.getDocumentByPath(sharedPath.c_str(), Mode::MatchAbsolute), docB);
    EXPECT_EQ(app.getDocumentByPath(otherPath.c_str(), Mode::MatchAbsolute), docC);

    ASSERT_TRUE(app.closeDocument(nameB.c_str()));
    EXPECT_EQ(app.getDocumentByPath(sharedPath.c_str(), Mode::MatchAbsolute), nullptr);
    EXPECT_EQ(app.getDocumentByPath(otherPath.c_str(), Mode::MatchAbsolute), docC);
}

TEST_F(DocumentCollaborationServiceTest, canonicalDocumentLookupRequiresLifecycleAdmission)
{
    tests::TempDirectory files {"fc_canonical_lookup"};
    const auto path = Base::FileInfo::pathToString(files.path() / "Target.FCStd");
    const auto alias = Base::FileInfo::pathToString(files.path() / "Alias.FCStd");
    ASSERT_TRUE(_document->saveAs(path.c_str()));
    std::error_code error;
    std::filesystem::create_symlink(path, alias, error);
    if (error) {
        GTEST_SKIP() << "Cannot create symbolic link: " << error.message();
    }

    auto& app = GetApplication();
    using Mode = Application::PathMatchMode;
    const auto otherName = app.getUniqueDocumentName("LookupOther");
    auto* other = app.newDocument(otherName.c_str());
    ASSERT_NE(other, nullptr);
    const Base::ScopeGuard closeOther([&] { app.closeDocument(otherName.c_str()); });
    const auto otherPath = Base::FileInfo::pathToString(files.path() / "Other.FCStd");
    ASSERT_TRUE(other->saveAs(otherPath.c_str()));
    const auto gate = Internal::DocumentCollaborationServiceTestAccess::lifetimeGate(
        _document->collaborationService());
    ASSERT_TRUE(gate);
    {
        std::lock_guard lock(gate->mutex);
        gate->sealed = true;
    }
    {
        const Base::ScopeGuard unseal([&] {
            std::lock_guard lock(gate->mutex);
            gate->sealed = false;
        });
        EXPECT_EQ(app.getDocumentByPath(path.c_str()), nullptr);
        EXPECT_EQ(app.getDocumentByPath(otherPath.c_str()), other);
        EXPECT_EQ(app.getDocumentByPath(alias.c_str(), Mode::MatchCanonical), nullptr);
    }
    ASSERT_EQ(app.getDocumentByPath(path.c_str()), _document);
    EXPECT_EQ(app.getDocumentByPath(alias.c_str(), Mode::MatchAbsolute), nullptr);
    EXPECT_EQ(app.getDocumentByPath(alias.c_str(), Mode::MatchCanonical), _document);
    EXPECT_EQ(app.getDocumentByPath(alias.c_str(), Mode::MatchCanonicalWarning), nullptr);

    {
        std::lock_guard lock(gate->mutex);
        gate->sealed = true;
    }
    const Base::ScopeGuard unseal([&] {
        std::lock_guard lock(gate->mutex);
        gate->sealed = false;
    });
    EXPECT_EQ(app.getDocumentByPath(alias.c_str(), Mode::MatchCanonical), nullptr);
    EXPECT_EQ(app.getDocumentByPath(alias.c_str(), Mode::MatchCanonicalWarning), nullptr);
}

TEST_F(DocumentCollaborationServiceTest, closeLookupPinsPreflightAndReleasesBeforeObservers)
{
    using Access = Internal::DocumentCollaborationServiceTestAccess;
    auto& application = GetApplication();
    const auto gate = Access::lifetimeGate(_document->collaborationService());
    ASSERT_TRUE(gate);
    BlockingTestDispatcher dispatcher;
    bool hookCalled = false;
    bool preflightPinned = false;
    bool recursiveResult = true;
    bool observerCalled = false;
    bool observerPinned = true;
    auto before = application.signalBeforeCloseDocumentLifecycleAdmission.connect(
        [&](Document& document) {
            if (&document != _document || hookCalled) return;
            hookCalled = true;
            {
                std::lock_guard lock(gate->mutex);
                const auto owner = gate->accessOwners.find(std::this_thread::get_id());
                preflightPinned = owner != gate->accessOwners.end() && owner->second > 0;
            }
            // Do not invoke a destructive recursive close on an unprotected baseline.
            if (preflightPinned) {
                recursiveResult = application.closeDocument(_documentName.c_str());
            }
        });
    auto deleted = application.signalDeleteDocument.connect([&](const Document& document) {
        if (&document != _document) return;
        observerCalled = true;
        std::lock_guard lock(gate->mutex);
        observerPinned = gate->accessOwners.contains(std::this_thread::get_id());
    });
    const Base::ScopeGuard disconnect([&] { before.disconnect(); deleted.disconnect(); });

    EXPECT_FALSE(application.closeDocument("NoSuchDocumentForCloseLookup"));
    {
        Document::PropertyMutationFrameGuard frame(*_document);
        EXPECT_FALSE(application.closeDocument(_documentName.c_str()));
    }
    {
        // A caller pin keeps this synthetic sealed-gate refusal safe on the baseline.
        const auto callerPin = Access::pinDocumentAccess(_document->collaborationService());
        ASSERT_TRUE(callerPin);
        {
            std::lock_guard lock(gate->mutex);
            gate->sealed = true;
        }
        const Base::ScopeGuard unseal([&] {
            std::lock_guard lock(gate->mutex);
            gate->sealed = false;
            gate->changed.notify_all();
        });
        EXPECT_FALSE(application.closeDocument(_documentName.c_str()));
    }
    {
        const auto callerPin = Access::pinDocumentAccess(_document->collaborationService());
        ASSERT_TRUE(callerPin);
        EXPECT_FALSE(application.closeDocument(_documentName.c_str()));
    }
    hookCalled = false;
    preflightPinned = false;
    recursiveResult = true;
    ASSERT_TRUE(application.closeDocument(_documentName.c_str()));
    EXPECT_TRUE(hookCalled);
    EXPECT_TRUE(preflightPinned);
    EXPECT_FALSE(recursiveResult);
    EXPECT_TRUE(observerCalled);
    EXPECT_FALSE(observerPinned);
    _document = nullptr;
}

TEST_F(DocumentCollaborationServiceTest, closeRefusesGateSealedDuringPreflight)
{
    using Access = Internal::DocumentCollaborationServiceTestAccess;
    auto& application = GetApplication();
    const auto gate = Access::lifetimeGate(_document->collaborationService());
    ASSERT_TRUE(gate);
    BlockingTestDispatcher dispatcher;
    bool hookCalled = false;
    bool closed = false;
    auto before = application.signalBeforeCloseDocumentLifecycleAdmission.connect(
        [&](Document& document) {
            if (&document != _document) return;
            hookCalled = true;
            std::lock_guard lock(gate->mutex);
            // Avoid fabricating a sealed gate around an unpinned baseline close.
            if (gate->accessOwners.contains(std::this_thread::get_id())) {
                gate->sealed = true;
            }
        });
    const Base::ScopeGuard restore([&] {
        before.disconnect();
        std::lock_guard lock(gate->mutex);
        if (!closed) gate->sealed = false;
        gate->changed.notify_all();
    });
    closed = application.closeDocument(_documentName.c_str());
    EXPECT_FALSE(closed);
    EXPECT_TRUE(hookCalled);
    if (closed) _document = nullptr;
}

TEST_F(DocumentCollaborationServiceTest, closePreflightCanRetireCallerPin)
{
    using Access = Internal::DocumentCollaborationServiceTestAccess;
    auto& application = GetApplication();
    const auto gate = Access::lifetimeGate(_document->collaborationService());
    ASSERT_TRUE(gate);
    BlockingTestDispatcher dispatcher;
    auto callerPin = Access::makeLifecyclePin(gate);
    ASSERT_TRUE(*callerPin);
    bool hookCalled = false;
    auto before = application.signalBeforeCloseDocumentLifecycleAdmission.connect(
        [&](Document& document) {
            if (&document == _document) {
                hookCalled = true;
                callerPin.reset();
            }
        });
    const Base::ScopeGuard disconnect([&] { before.disconnect(); });
    const bool closed = application.closeDocument(_documentName.c_str());
    EXPECT_TRUE(closed);
    EXPECT_TRUE(hookCalled);
    EXPECT_FALSE(callerPin);
    if (closed) _document = nullptr;
}

TEST_F(DocumentCollaborationServiceTest, lifecyclePinRequiresTheExpectedDocument)
{
    using Access = Internal::DocumentCollaborationServiceTestAccess;
    auto& application = GetApplication();
    const auto otherName = application.getUniqueDocumentName("DifferentPinDocument");
    auto* other = application.newDocument(otherName.c_str());
    ASSERT_NE(other, nullptr);
    const Base::ScopeGuard closeOther([&] { application.closeDocument(otherName.c_str()); });

    auto& service = _document->collaborationService();
    ASSERT_FALSE(service.closeAdmissionActive());
    {
        const auto wrong = Access::pinDocumentAccess(service, other);
        EXPECT_FALSE(wrong);
        EXPECT_EQ(wrong.document(), nullptr);
        EXPECT_FALSE(service.closeAdmissionActive());
    }
    EXPECT_THROW(static_cast<void>(Access::acquireXLinkPin(service, other)), Base::RuntimeError);
    EXPECT_FALSE(service.closeAdmissionActive());
    {
        const auto missing = Access::pinDocumentAccess(service, nullptr);
        EXPECT_FALSE(missing);
        EXPECT_EQ(missing.document(), nullptr);
        EXPECT_FALSE(service.closeAdmissionActive());
    }
    {
        const auto correct = Access::pinDocumentAccess(service, _document);
        EXPECT_TRUE(correct);
        EXPECT_EQ(correct.document(), _document);
        EXPECT_TRUE(service.closeAdmissionActive());
    }
    EXPECT_FALSE(service.closeAdmissionActive());
}

TEST_F(DocumentCollaborationServiceTest, filenameXLinkCanRetryAfterPinAllocationFails)
{
    using Access = Internal::DocumentCollaborationServiceTestAccess;
    tests::TempDirectory files {"fc_xlink_pin_failure"};
    const auto sourcePath = Base::FileInfo::pathToString(files.path() / "Source.FCStd");
    const auto ownerPath = Base::FileInfo::pathToString(files.path() / "Owner.FCStd");
    ASSERT_TRUE(_document->saveAs(sourcePath.c_str()));

    auto& application = GetApplication();
    const auto ownerName = application.getUniqueDocumentName("XLinkRetryOwner");
    auto* ownerDocument = application.newDocument(ownerName.c_str(), "XLink retry");
    ASSERT_NE(ownerDocument, nullptr);
    const Base::ScopeGuard closeOwner([&] { application.closeDocument(ownerName.c_str()); });
    auto* holder = ownerDocument->addObject<FeatureTest>("Holder");
    auto* localTarget = ownerDocument->addObject<FeatureTest>("LocalTarget");
    ASSERT_NE(holder, nullptr);
    ASSERT_NE(localTarget, nullptr);
    ASSERT_TRUE(ownerDocument->saveAs(ownerPath.c_str()));

    auto* link = dynamic_cast<PropertyXLink*>(
        holder->addDynamicProperty("App::PropertyXLink", "Reference"));
    ASSERT_NE(link, nullptr);
    link->setValue(localTarget);
    ASSERT_EQ(link->getValue(), localTarget);

    {
        const Base::ScopeGuard clearFault([&] { Access::failNextLifecycleOwnerInsert(false); });
        Access::failNextLifecycleOwnerInsert(true);
        EXPECT_THROW(link->setValue(std::string(sourcePath), std::string("Target"), {"Face1"}),
                     std::bad_alloc);
    }
    EXPECT_EQ(link->getValue(), localTarget);
    EXPECT_FALSE(_document->collaborationService().closeAdmissionActive());

    ASSERT_NO_THROW(link->setValue(std::string(sourcePath), std::string("Target"), {"Face1"}));
    EXPECT_EQ(link->getValue(), _target);
    EXPECT_EQ(link->getDocument(), _document);
    EXPECT_STREQ(link->getSubName(), "Face1");
}

TEST_F(DocumentCollaborationServiceTest, lifecyclePinFailureDoesNotStrandGateOrClose)
{
    using Access = Internal::DocumentCollaborationServiceTestAccess;
    auto& service = _document->collaborationService();
    const auto gate = Access::lifetimeGate(service);
    ASSERT_TRUE(gate);

    std::size_t initialCount;
    decltype(gate->accessOwners) initialOwners;
    {
        std::lock_guard lock(gate->mutex);
        initialCount = gate->activeAccesses;
        initialOwners = gate->accessOwners;
        ASSERT_EQ(initialCount, 0U);
        ASSERT_TRUE(initialOwners.empty());
        ASSERT_EQ(initialOwners.count(std::this_thread::get_id()), 0U);
    }
    // On an intentionally failing candidate, repair this isolated test gate
    // only after recording the assertion, so fixture teardown cannot hang.
    struct RestoreTestState {
        std::shared_ptr<Internal::CollaborationServiceLifetimeGate> gate;
        std::size_t count;
        decltype(gate->accessOwners) owners;
        ~RestoreTestState()
        {
            Access::failNextLifecycleOwnerInsert(false);
            Access::setPostLifecycleAdmissionHook(nullptr);
            std::lock_guard lock(gate->mutex);
            gate->activeAccesses = count;
            gate->accessOwners = owners;
            gate->changed.notify_all();
        }
    } restore {gate, initialCount, initialOwners};
    const auto unchanged = [&] {
        std::lock_guard lock(gate->mutex);
        return gate->activeAccesses == initialCount && gate->accessOwners == initialOwners;
    };

    Access::failNextLifecycleOwnerInsert(true);
    EXPECT_THROW(static_cast<void>(Access::pinDocumentAccess(service)), std::bad_alloc);
    const bool allocationUnchanged = unchanged();
    EXPECT_TRUE(allocationUnchanged);
    if (!allocationUnchanged) return;

    Access::setPostLifecycleAdmissionHook(+[] { throw std::runtime_error("pin hook failed"); });
    EXPECT_THROW(static_cast<void>(Access::pinDocumentAccess(service)), std::runtime_error);
    Access::setPostLifecycleAdmissionHook(nullptr);
    const bool hookUnchanged = unchanged();
    EXPECT_TRUE(hookUnchanged);
    if (!hookUnchanged) return;

    {
        const auto pin = Access::pinDocumentAccess(service);
        ASSERT_TRUE(pin);
        std::lock_guard lock(gate->mutex);
        EXPECT_EQ(gate->activeAccesses, initialCount + 1);
        EXPECT_EQ(gate->accessOwners.at(std::this_thread::get_id()), 1U);
    }
    EXPECT_TRUE(unchanged());
    EXPECT_TRUE(App::GetApplication().closeDocument(_documentName.c_str()));
}
#endif

TEST_F(DocumentCollaborationServiceTest,
       idlePresentationCompatibilityHappyPathAppliesExactlyOnce)
{
    int calls = 0;
    const auto wildcard = DocumentRevisionKey::unknownModelMutation();
    const auto before = _document->collaborationRevisions().current(wildcard);
    const auto result = _document->collaborationService().commitCompatibilityMutation(
        {}, [&] {
            ++calls;
            _target->Label.setValue("After");
        });
    EXPECT_EQ(result.status, DocumentCommitStatus::Committed) << result.message;
    EXPECT_EQ(calls, 1);
    EXPECT_EQ(_target->Label.getStrValue(), "After");
    EXPECT_EQ(_document->collaborationRevisions().current(wildcard), before + 1);
}

TEST_F(DocumentCollaborationServiceTest,
       idlePresentationRefreshDefersCompatibilityWithoutApplyingThenCommitsOnce)
{
    std::atomic_int calls {0};
    const auto wildcard = DocumentRevisionKey::unknownModelMutation();
    const auto before = _document->collaborationRevisions().current(wildcard);
    std::optional<LivePresentationRefreshScope> refresh(std::in_place);
    ASSERT_TRUE(refresh->acquired());
    std::promise<void> entered;
    auto started = entered.get_future();
    auto result = _document->executionLane()->postToOwner([&] {
        Base::PyGILStateLocker gil;
        entered.set_value();
        return _document->collaborationService().commitCompatibilityMutation(
            {}, [&] {
                ++calls;
                _target->Label.setValue("After");
            });
    });
    started.wait();
    EXPECT_EQ(result.wait_for(std::chrono::milliseconds(100)), std::future_status::timeout);
    EXPECT_EQ(calls.load(), 0);
    EXPECT_EQ(_target->Label.getStrValue(), "Before");
    EXPECT_EQ(_document->collaborationRevisions().current(wildcard), before);
    refresh.reset();
    const auto committed = result.get();
    EXPECT_EQ(committed.status, DocumentCommitStatus::Committed) << committed.message;
    EXPECT_EQ(calls.load(), 1);
    EXPECT_EQ(_target->Label.getStrValue(), "After");
    EXPECT_EQ(_document->collaborationRevisions().current(wildcard), before + 1);
}

TEST_P(DeferredCompatibilityAdmissionTest, recapturesInternalFenceAfterRefresh)
{
    std::atomic_int calls {0};
    const auto wildcard = DocumentRevisionKey::unknownModelMutation();
    const auto before = _document->collaborationRevisions().current(wildcard);
    CompatibilityWaitLatch latch;
    std::optional<LivePresentationRefreshScope> refresh(std::in_place);
    ASSERT_TRUE(refresh->acquired());
    auto result = _document->executionLane()->postToOwner([&] {
        return _document->collaborationService().commitCompatibilityMutationWithPolicy(
            {}, [&] {
                ++calls;
                _target->Label.setValue("After");
            }, GetParam());
    });
    latch.entered.wait();
    {
        // The admission hook holds the owner after releasing the document mutex.
        EXPECT_EQ(calls.load(), 0);
        EXPECT_EQ(result.wait_for(std::chrono::seconds(0)), std::future_status::timeout);
        static_cast<void>(_document->collaborationRevisions().publish(
            std::vector<DocumentRevisionKey> {wildcard}));
        EXPECT_EQ(_document->collaborationRevisions().current(wildcard), before + 1);
    }
    refresh.reset();
    latch.release();
    const auto committed = result.get();
    EXPECT_EQ(committed.status, DocumentCommitStatus::Committed) << committed.message;
    EXPECT_EQ(calls.load(), 1);
    EXPECT_EQ(_target->Label.getStrValue(), "After");
    EXPECT_EQ(_document->collaborationRevisions().current(wildcard), before + 2);
}

INSTANTIATE_TEST_SUITE_P(
    RecomputePolicies,
    DeferredCompatibilityAdmissionTest,
    ::testing::Values(CollaborationCompatibilityRecomputePolicy::Eager,
                      CollaborationCompatibilityRecomputePolicy::Deferred));

TEST_F(DocumentCollaborationServiceTest,
       idlePresentationRefreshSettlesNewPendingWorkBeforeCompatibilityFence)
{
    auto* target = freecad_cast<FeatureTest*>(_target);
    ASSERT_NE(target, nullptr);
    const auto executionsBefore = target->ExecCount.getValue();
    std::atomic_int calls {0};
    CompatibilityWaitLatch latch;
    std::optional<LivePresentationRefreshScope> refresh(std::in_place);
    ASSERT_TRUE(refresh->acquired());
    auto result = _document->executionLane()->postToOwner([&] {
        return _document->collaborationService().commitCompatibilityMutation(
            {}, [&] {
                ++calls;
                EXPECT_GT(target->ExecCount.getValue(), executionsBefore);
                EXPECT_FALSE(_document->mustExecute());
                _target->Label.setValue("After");
            });
    });
    latch.entered.wait();
    {
        // Publish new pending work while presentation admission is deferred.
        EXPECT_EQ(calls.load(), 0);
        target->touch();
        EXPECT_TRUE(_document->mustExecute());
    }
    refresh.reset();
    latch.release();
    const auto committed = result.get();
    EXPECT_EQ(committed.status, DocumentCommitStatus::Committed) << committed.message;
    EXPECT_EQ(calls.load(), 1);
    EXPECT_EQ(_target->Label.getStrValue(), "After");
}

TEST_F(
    DocumentCollaborationServiceTest,
    idlePresentationRefreshCapturesCompatibilityRevisionsAfterAdmission
)
{
    auto* length = dynamic_cast<PropertyLength*>(
        _target->addDynamicProperty("App::PropertyLength", "Length", "Size", "", App::Prop_Output)
    );
    ASSERT_NE(length, nullptr);
    _document->recompute();
    std::atomic_int calls {0};
    std::optional<LivePresentationRefreshScope> refresh(std::in_place);
    ASSERT_TRUE(refresh->acquired());
    std::promise<void> entered;
    auto started = entered.get_future();
    auto result = _document->executionLane()->postToOwner([&] {
        Base::PyGILStateLocker gil;
        entered.set_value();
        return _document->collaborationService().commitCompatibilityMutation(
            {CollaborationCompatibilityScope::Structural, {}, {}, {}},
            [&] {
                ++calls;
                _target->Label.setValue("After");
            }
        );
    });
    started.wait();
    EXPECT_EQ(result.wait_for(std::chrono::milliseconds(100)), std::future_status::timeout);
    EXPECT_EQ(calls.load(), 0);
    // A real automatic resize publishes while compatibility is awaiting admission.
    length->setValue(42.0);
    refresh.reset();
    const auto committed = result.get();
    EXPECT_EQ(committed.status, DocumentCommitStatus::Committed) << committed.message;
    EXPECT_EQ(calls.load(), 1);
    EXPECT_DOUBLE_EQ(length->getValue(), 42.0);
}

TEST_F(DocumentCollaborationServiceTest, compatibilityWaitSettlesNewPendingRecomputeBeforeCapture)
{
    auto* target = freecad_cast<FeatureTest*>(_target);
    ASSERT_NE(target, nullptr);
    ASSERT_FALSE(_document->mustExecute());
    const auto executionsBefore = target->ExecCount.getValue();
    CompatibilityWaitLatch latch;
    std::optional<LivePresentationRefreshScope> refresh(std::in_place);
    ASSERT_TRUE(refresh->acquired());
    int calls = 0;
    auto pending = _document->executionLane()->postToOwner([&] {
        return _document->collaborationService().commitCompatibilityMutation({}, [&] {
            ++calls;
            EXPECT_GT(target->ExecCount.getValue(), executionsBefore);
            target->Label.setValue("After");
        });
    });
    latch.entered.wait();
    target->touch();
    ASSERT_TRUE(_document->mustExecute());
    refresh.reset();
    latch.release();
    const auto result = pending.get();
    EXPECT_EQ(result.status, DocumentCommitStatus::Committed) << result.message;
    EXPECT_EQ(calls, 1);
    EXPECT_EQ(target->Label.getStrValue(), "After");
    EXPECT_FALSE(_document->mustExecute());
}

TEST_F(
    DocumentCollaborationServiceTest,
    compatibilityNativeTransactionBusyPrecedesForeignRefreshWait
)
{
    _document->openTransaction("caller transaction");
    CompatibilityWaitLatch latch;
    std::optional<LivePresentationRefreshScope> refresh(std::in_place);
    ASSERT_TRUE(refresh->acquired());
    int calls = 0;
    std::promise<void> entered;
    auto started = entered.get_future();
    auto pending = _document->executionLane()->postToOwner([&] {
        entered.set_value();
        return _document->collaborationService().commitCompatibilityMutation({}, [&] { ++calls; });
    });
    started.wait();
    EXPECT_EQ(pending.wait_for(std::chrono::seconds(1)), std::future_status::ready);
    // On the regression, admission waits and aborting the native transaction
    // turns an initially inadmissible callback into a successful commit.
    _document->abortTransaction();
    refresh.reset();
    latch.release();
    const auto result = pending.get();
    EXPECT_EQ(result.status, DocumentCommitStatus::Busy) << result.message;
    EXPECT_EQ(result.message, "document already has a native transaction in progress");
    EXPECT_FALSE(result.presentationAdmissionDeferred);
    EXPECT_EQ(calls, 0);
}

TEST_F(DocumentCollaborationServiceTest, compatibilityWaitRechecksNativeTransactionBeforeAdmission)
{
    CompatibilityWaitLatch latch;
    std::optional<LivePresentationRefreshScope> refresh(std::in_place);
    ASSERT_TRUE(refresh->acquired());
    int calls = 0;
    auto pending = _document->executionLane()->postToOwner([&] {
        return _document->collaborationService().commitCompatibilityMutation({}, [&] { ++calls; });
    });
    latch.entered.wait();
    _document->openTransaction("opened while waiting");
    refresh.reset();
    latch.release();
    const auto result = pending.get();
    _document->abortTransaction();
    EXPECT_EQ(result.status, DocumentCommitStatus::Busy) << result.message;
    EXPECT_EQ(result.message, "document already has a native transaction in progress");
    EXPECT_EQ(calls, 0);
    const auto next = _document->collaborationService().commitCompatibilityMutation({}, [&] {
        ++calls;
    });
    EXPECT_TRUE(next.committed()) << next.message;
    EXPECT_EQ(calls, 1);
}

TEST_F(DocumentCollaborationServiceTest, compatibilityAdmissionReleasedBeforeDeferredObservers)
{
    int observers = 0;
    auto connection = _document->signalChangedObject.connect([&](const DocumentObject& object,
                                                                 const Property& property) {
        if (&object != _target || &property != &_target->Label) {
            return;
        }
        ++observers;
        EXPECT_FALSE(atomicPresentationMutationAdmissionHeldFor(*_document));
        LivePresentationRefreshScope refresh;
        EXPECT_TRUE(refresh.acquired());
        EXPECT_EQ(object.Label.getStrValue(), "After");
    });
    const auto result = _document->collaborationService().commitCompatibilityMutation({}, [&] {
        EXPECT_TRUE(atomicPresentationMutationAdmissionHeldFor(*_document));
        _target->Label.setValue("After");
        EXPECT_EQ(observers, 0);
    });
    connection.disconnect();
    EXPECT_TRUE(result.committed()) << result.message;
    EXPECT_EQ(observers, 1);
}

TEST_F(DocumentCollaborationServiceTest, compatibilityAdmissionReacquiredAfterEarlyBusyAndConflict)
{
    for (const auto status : {DocumentCommitStatus::Busy, DocumentCommitStatus::Conflict}) {
        SCOPED_TRACE(documentCommitStatusName(status));
        auto prepared = prepare("early-refusal", "Must not apply");
        if (status == DocumentCommitStatus::Busy) {
            _document->openTransaction("caller transaction");
        }
        else {
            _target->Label.setValue("Intervening change");
        }
        const auto rejected = _document->executionLane()->dispatchToOwner([&] {
            return Internal::DocumentCommitCoordinatorTestAccess::commitWithAdmission(
                *_document,
                prepared
            );
        });
        if (status == DocumentCommitStatus::Busy) {
            _document->abortTransaction();
        }
        EXPECT_EQ(rejected.status, status) << rejected.message;
        EXPECT_FALSE(atomicPresentationMutationAdmissionHeldFor(*_document));
        {
            LivePresentationRefreshScope refresh;
            EXPECT_TRUE(refresh.acquired());
        }
        int calls = 0;
        const auto next = _document->collaborationService().commitCompatibilityMutation({}, [&] {
            ++calls;
            EXPECT_TRUE(atomicPresentationMutationAdmissionHeldFor(*_document));
            _target->Label.setValue("Next commit");
        });
        EXPECT_TRUE(next.committed()) << next.message;
        EXPECT_EQ(calls, 1);
        EXPECT_FALSE(atomicPresentationMutationAdmissionHeldFor(*_document));
    }
}

TEST_F(DocumentCollaborationServiceTest,
       idlePresentationRefreshDefersPreexistingEagerRecomputeBeforeCompatibility)
{
    auto* target = freecad_cast<FeatureTest*>(_target);
    ASSERT_NE(target, nullptr);
    const auto executionsBefore = target->ExecCount.getValue();
    target->touch();
    ASSERT_TRUE(_document->mustExecute());
    std::atomic_int calls {0};
    std::optional<LivePresentationRefreshScope> refresh(std::in_place);
    ASSERT_TRUE(refresh->acquired());
    std::promise<void> entered;
    auto started = entered.get_future();
    auto result = _document->executionLane()->postToOwner([&] {
        Base::PyGILStateLocker gil;
        entered.set_value();
        return _document->collaborationService().commitCompatibilityMutation(
            {}, [&] {
                ++calls;
                _target->Label.setValue("After");
            });
    });
    started.wait();
    EXPECT_EQ(result.wait_for(std::chrono::milliseconds(100)), std::future_status::timeout);
    EXPECT_EQ(calls.load(), 0);
    EXPECT_EQ(target->ExecCount.getValue(), executionsBefore);
    auto callbackAccess = std::async(std::launch::async, [&] {
        Base::PyGILStateLocker gil;
        return _document->collaborationService().sessionStatus(_session.sessionId());
    });
    EXPECT_EQ(callbackAccess.wait_for(std::chrono::milliseconds(100)), std::future_status::ready);
    refresh.reset();
    EXPECT_TRUE(callbackAccess.get().has_value());
    const auto committed = result.get();
    EXPECT_EQ(committed.status, DocumentCommitStatus::Committed) << committed.message;
    EXPECT_EQ(calls.load(), 1);
    EXPECT_GT(target->ExecCount.getValue(), executionsBefore);
    EXPECT_EQ(_target->Label.getStrValue(), "After");
}

TEST_F(DocumentCollaborationServiceTest,
       idlePresentationRefreshDefersPreparedEditAndPreservesPayload)
{
    auto prepared = prepare("presentation-deferral", "After", "record-thread");
    {
        std::lock_guard lock(InstrumentationMutex);
        ApplyThreads.clear();
    }
    std::optional<LivePresentationRefreshScope> refresh(std::in_place);
    ASSERT_TRUE(refresh->acquired());
    std::promise<void> entered;
    auto started = entered.get_future();
    auto result = _document->executionLane()->postToOwner([&] {
        entered.set_value();
        return _document->collaborationService().commitEdit(_session.sessionId(), prepared);
    });
    started.wait();
    EXPECT_EQ(result.wait_for(std::chrono::milliseconds(100)), std::future_status::timeout);
    EXPECT_EQ(_target->Label.getStrValue(), "Before");
    refresh.reset();
    const auto committed = result.get();
    EXPECT_EQ(committed.status, DocumentCommitStatus::Committed) << committed.message;
    EXPECT_EQ(committed.operationId, "presentation-deferral");
    EXPECT_EQ(_target->Label.getStrValue(), "After");
    std::lock_guard lock(InstrumentationMutex);
    ASSERT_EQ(ApplyThreads.size(), 1U);
    EXPECT_EQ(ApplyThreads.front(), _document->executionLane()->ownerThreadId());
}

TEST_F(DocumentCollaborationServiceTest,
       idlePresentationRefreshRevalidatesSessionCancellationBeforePreparedApply)
{
    auto prepared = prepare("presentation-cancel", "Must Not Apply");
    std::optional<LivePresentationRefreshScope> refresh(std::in_place);
    ASSERT_TRUE(refresh->acquired());
    std::promise<void> entered;
    auto started = entered.get_future();
    auto result = _document->executionLane()->postToOwner([&] {
        entered.set_value();
        return _document->collaborationService().commitEdit(_session.sessionId(), prepared);
    });
    started.wait();
    EXPECT_EQ(result.wait_for(std::chrono::milliseconds(100)), std::future_status::timeout);
    EXPECT_TRUE(_document->collaborationService().cancelEdit(_session.sessionId(), "refresh cancelled"));
    refresh.reset();
    const auto cancelled = result.get();
    EXPECT_EQ(cancelled.status, DocumentCommitStatus::Cancelled) << cancelled.message;
    EXPECT_EQ(cancelled.message, "refresh cancelled");
    EXPECT_EQ(_target->Label.getStrValue(), "Before");
}

TEST_F(DocumentCollaborationServiceTest,
       idlePresentationRefreshRevalidatesRevisionBeforePreparedApply)
{
    auto prepared = prepare("presentation-conflict", "Must Not Apply");
    std::optional<LivePresentationRefreshScope> refresh(std::in_place);
    ASSERT_TRUE(refresh->acquired());
    std::promise<void> entered;
    auto started = entered.get_future();
    auto result = _document->executionLane()->postToOwner([&] {
        entered.set_value();
        return _document->collaborationService().commitEdit(_session.sessionId(), prepared);
    });
    started.wait();
    EXPECT_EQ(result.wait_for(std::chrono::milliseconds(100)), std::future_status::timeout);
    _target->Label.setValue("Intervening change");
    refresh.reset();
    const auto conflict = result.get();
    EXPECT_EQ(conflict.status, DocumentCommitStatus::Conflict) << conflict.message;
    EXPECT_EQ(_target->Label.getStrValue(), "Intervening change");
}

TEST_F(DocumentCollaborationServiceTest,
       idlePresentationRefreshKeepsCallerPreparedFenceAfterRevisionBump)
{
    auto prepared = prepare("presentation-conflict", "Must Not Apply");
    std::optional<LivePresentationRefreshScope> refresh(std::in_place);
    ASSERT_TRUE(refresh->acquired());
    std::promise<void> entered;
    auto started = entered.get_future();
    auto result = _document->executionLane()->postToOwner([&] {
        Base::PyGILStateLocker gil;
        entered.set_value();
        return _document->collaborationService().commitEdit(_session.sessionId(), prepared);
    });
    started.wait();
    {
        Base::PyGILStateLocker gil;
        EXPECT_EQ(result.wait_for(std::chrono::seconds(0)), std::future_status::timeout);
        _target->Label.setValue("Intervening change");
    }
    refresh.reset();
    const auto conflict = result.get();
    EXPECT_EQ(conflict.status, DocumentCommitStatus::Conflict) << conflict.message;
    EXPECT_EQ(_target->Label.getStrValue(), "Intervening change");
}

TEST_F(DocumentCollaborationServiceTest,
       idlePresentationRefreshOwnerReentryReturnsBusyWithoutApplying)
{
    int calls = 0;
    const auto result = _document->executionLane()->dispatchToOwner([&] {
        LivePresentationRefreshScope refresh;
        EXPECT_TRUE(refresh.acquired());
        return _document->collaborationService().commitCompatibilityMutation(
            {}, [&] { ++calls; });
    });
    EXPECT_EQ(result.status, DocumentCommitStatus::Busy);
    EXPECT_EQ(calls, 0);
    EXPECT_EQ(_target->Label.getStrValue(), "Before");
}

TEST_F(DocumentCollaborationServiceTest,
       idlePresentationUnrelatedTransactionBusyRemainsTerminal)
{
    _document->openTransaction("caller transaction");
    int calls = 0;
    const auto result = _document->collaborationService().commitCompatibilityMutation(
        {}, [&] { ++calls; });
    _document->abortTransaction();
    EXPECT_EQ(result.status, DocumentCommitStatus::Busy);
    EXPECT_EQ(calls, 0);
    EXPECT_EQ(_target->Label.getStrValue(), "Before");
}

TEST_F(DocumentCollaborationServiceTest,
       idlePresentationNestedSerializedCompatibilityNeverWaitsWithOuterLock)
{
    int calls = 0;
    DocumentCommitResult nested;
    std::optional<LivePresentationRefreshScope> refresh(std::in_place);
    ASSERT_TRUE(refresh->acquired());
    std::promise<void> entered;
    auto started = entered.get_future();
    auto result = _document->executionLane()->postToOwner([&] {
        Base::PyGILStateLocker gil;
        entered.set_value();
        return _document->collaborationService().serializeCompatibilityCallback([&] {
            nested = _document->collaborationService().commitCompatibilityMutation(
                {}, [&] { ++calls; });
        });
    });
    started.wait();
    // A nested call cannot drop the serializer's recursive lock depth, so
    // admission must return Busy rather than await the foreign refresh.
    EXPECT_EQ(result.wait_for(std::chrono::milliseconds(100)), std::future_status::ready);
    refresh.reset();
    const auto serialized = result.get();
    EXPECT_TRUE(serialized.committed()) << serialized.message;
    EXPECT_EQ(nested.status, DocumentCommitStatus::Busy) << nested.message;
    EXPECT_EQ(calls, 0);
    EXPECT_EQ(_target->Label.getStrValue(), "Before");
}

TEST_F(DocumentCollaborationServiceTest,
       idlePresentationAtomicEagerSettlementReleasesGilAndCommitMutex)
{
    auto* target = freecad_cast<FeatureTest*>(_target);
    ASSERT_NE(target, nullptr);
    const auto executionsBefore = target->ExecCount.getValue();
    const auto visibilityBefore = target->Visibility.getValue();
    target->touch();
    ASSERT_TRUE(_document->mustExecute());
    auto& service = _document->collaborationService();
    const std::vector<CollaborationAtomicPresentationWrite> allowedWrites {
        {_document->collaborationObjectIdentity(*_target), "Visibility"}};
    std::atomic_int calls {0};
    std::optional<CollaborationAtomicCommitPointResult> committedStep;
    std::optional<LivePresentationRefreshScope> refresh(std::in_place);
    ASSERT_TRUE(refresh->acquired());
    std::promise<void> entered;
    auto started = entered.get_future();
    auto result = _document->executionLane()->postToOwner([&] {
        Base::PyGILStateLocker gil;
        entered.set_value();
        return Internal::DocumentCollaborationServiceTestAccess::serializeAtomic(
            service,
            [&] {
                ++calls;
                target->Visibility.setValue(!visibilityBefore);
                committedStep.emplace(
                    Internal::DocumentCollaborationServiceTestAccess::commitAtomic(service));
            },
            allowedWrites);
    });
    started.wait();
    EXPECT_EQ(result.wait_for(std::chrono::milliseconds(100)), std::future_status::timeout);
    EXPECT_EQ(calls.load(), 0);
    auto callbackAccess = std::async(std::launch::async, [&] {
        Base::PyGILStateLocker gil;
        return service.sessionStatus(_session.sessionId());
    });
    EXPECT_EQ(callbackAccess.wait_for(std::chrono::milliseconds(100)), std::future_status::ready);
    refresh.reset();
    EXPECT_TRUE(callbackAccess.get().has_value());
    const auto committed = result.get();
    EXPECT_TRUE(committed.committed()) << committed.message;
    EXPECT_EQ(calls.load(), 1);
    ASSERT_TRUE(committedStep.has_value());
    EXPECT_TRUE(committedStep->committed) << committedStep->diagnostic;
    EXPECT_GT(target->ExecCount.getValue(), executionsBefore);
    EXPECT_EQ(target->Visibility.getValue(), !visibilityBefore);
}

TEST_F(DocumentCollaborationServiceTest,
       idlePresentationForeignDocumentCompatibilityHappyPathCommitsOnce)
{
    const auto name = App::GetApplication().getUniqueDocumentName("foreignCompatibility");
    auto* foreign = App::GetApplication().newDocument(name.c_str());
    auto* target = foreign->addObject<FeatureTest>("ForeignTarget");
    foreign->recompute();
    int calls = 0;
    const auto result = _document->executionLane()->dispatchToOwner([&] {
        return foreign->collaborationService().commitCompatibilityMutation({}, [&] {
            ++calls;
            target->Label.setValue("After");
        });
    });
    EXPECT_TRUE(result.committed()) << result.message;
    EXPECT_EQ(calls, 1);
    EXPECT_EQ(target->Label.getStrValue(), "After");
    App::GetApplication().closeDocument(name.c_str());
}

TEST_F(DocumentCollaborationServiceTest,
       idlePresentationNestedForeignDocumentCompatibilityReturnsBusyBeforeDispatch)
{
    const auto name = App::GetApplication().getUniqueDocumentName("foreignSerializedCompatibility");
    auto* foreign = App::GetApplication().newDocument(name.c_str());
    auto* target = foreign->addObject<FeatureTest>("ForeignTarget");
    target->Label.setValue("Before");
    foreign->recompute();
    int calls = 0;
    DocumentCommitResult nested;
    std::optional<LivePresentationRefreshScope> refresh(std::in_place);
    ASSERT_TRUE(refresh->acquired());
    std::promise<void> entered;
    auto started = entered.get_future();
    auto result = _document->executionLane()->postToOwner([&] {
        Base::PyGILStateLocker gil;
        entered.set_value();
        return _document->collaborationService().serializeCompatibilityCallback([&] {
            nested = foreign->collaborationService().commitCompatibilityMutation(
                {}, [&] {
                    ++calls;
                    target->Label.setValue("Must Not Apply");
                });
        });
    });
    started.wait();
    EXPECT_EQ(result.wait_for(std::chrono::milliseconds(100)), std::future_status::ready);
    auto callbackAccess = std::async(std::launch::async, [&] {
        return _document->collaborationService().sessionStatus(_session.sessionId());
    });
    EXPECT_EQ(callbackAccess.wait_for(std::chrono::milliseconds(100)), std::future_status::ready);
    auto gilAccess = std::async(std::launch::async, [] {
        Base::PyGILStateLocker gil;
        return PyGILState_Check() != 0;
    });
    EXPECT_EQ(gilAccess.wait_for(std::chrono::milliseconds(100)), std::future_status::ready);
    refresh.reset();
    EXPECT_TRUE(gilAccess.get());
    EXPECT_TRUE(callbackAccess.get().has_value());
    EXPECT_TRUE(result.get().committed());
    EXPECT_EQ(nested.status, DocumentCommitStatus::Busy) << nested.message;
    EXPECT_FALSE(nested.presentationAdmissionDeferred);
    EXPECT_EQ(calls, 0);
    EXPECT_EQ(target->Label.getStrValue(), "Before");
    App::GetApplication().closeDocument(name.c_str());
}

TEST_F(DocumentCollaborationServiceTest,
       compatibilityPostconditionRunsAfterRecomputeBeforeCommit)
{
    std::vector<std::string> events;
    auto* target = freecad_cast<FeatureTest*>(_target);
    ASSERT_NE(target, nullptr);
    const auto executeCallsBefore = target->ExecCount.getValue();
    CollaborationCompatibilityMutation mutation;

    const auto result =
        _document->collaborationService().commitCompatibilityMutationWithPostcondition(
            std::move(mutation),
            [&] {
                events.emplace_back("apply");
                target->Label.setValue("After");
                target->touch();
            },
            [&] {
                events.emplace_back("postcondition");
                return target->Label.getStrValue() == "After"
                    && target->ExecCount.getValue() > executeCallsBefore;
            });

    EXPECT_TRUE(result.committed());
    EXPECT_EQ(events, (std::vector<std::string> {"apply", "postcondition"}));
    EXPECT_GT(target->ExecCount.getValue(), executeCallsBefore);
    EXPECT_EQ(target->Label.getStrValue(), "After");
}

TEST_F(DocumentCollaborationServiceTest,
       failedCompatibilityPostconditionRollsBackAfterRecompute)
{
    std::vector<std::string> events;
    auto* target = freecad_cast<FeatureTest*>(_target);
    ASSERT_NE(target, nullptr);
    const auto executeCallsBefore = target->ExecCount.getValue();
    bool observedRecompute = false;
    CollaborationCompatibilityMutation mutation;

    const auto result =
        _document->collaborationService().commitCompatibilityMutationWithPostcondition(
            std::move(mutation),
            [&] {
                events.emplace_back("apply");
                target->Label.setValue("Must roll back");
                target->touch();
            },
            [&] {
                events.emplace_back("postcondition");
                observedRecompute = target->ExecCount.getValue() > executeCallsBefore;
                return false;
            });

    EXPECT_EQ(result.status, DocumentCommitStatus::PostconditionFailed);
    EXPECT_EQ(events, (std::vector<std::string> {"apply", "postcondition"}));
    EXPECT_TRUE(observedRecompute);
    EXPECT_EQ(target->Label.getStrValue(), "Before");
}

TEST_F(DocumentCollaborationServiceTest,
       compatibilityPostconditionCannotCommitAnUnvalidatedWrite)
{
    auto* target = freecad_cast<FeatureTest*>(_target);
    ASSERT_NE(target, nullptr);
    CollaborationCompatibilityMutation mutation;

    const auto result =
        _document->collaborationService().commitCompatibilityMutationWithPostcondition(
            std::move(mutation),
            [&] {
                target->Label.setValue("Applied");
                target->touch();
            },
            [&] {
                target->Label.setValue("Unvalidated postcondition write");
                return true;
            });

    EXPECT_EQ(result.status, DocumentCommitStatus::PostconditionFailed);
    EXPECT_NE(result.message.find("attempted to mutate"), std::string::npos);
    EXPECT_EQ(target->Label.getStrValue(), "Before");
}

TEST_F(DocumentCollaborationServiceTest,
       nativeRejectionAfterSuccessfulCompatibilityPostconditionReleasesNoCommit)
{
    auto* target = freecad_cast<FeatureTest*>(_target);
    ASSERT_NE(target, nullptr);
    const auto wildcard = DocumentRevisionKey::unknownModelMutation();
    bool inspected = false;
    CollaborationCompatibilityMutation mutation;
    gPreReservationPublishDocument = _document;
    gPreReservationPublishWildcard = wildcard;
    Internal::DocumentCommitCoordinatorTestAccess::setPreReservationHook(
        publishPreReservationWildcard);

    const auto result =
        _document->collaborationService().commitCompatibilityMutationWithPostcondition(
            std::move(mutation),
            [&] {
                target->Label.setValue("Applied");
                target->touch();
            },
            [&] {
                inspected = target->Label.getStrValue() == "Applied";
                return inspected;
            });
    Internal::DocumentCommitCoordinatorTestAccess::setPreReservationHook(nullptr);

    EXPECT_TRUE(inspected);
    EXPECT_EQ(result.status, DocumentCommitStatus::Conflict);
    EXPECT_FALSE(result.committed());
    EXPECT_EQ(target->Label.getStrValue(), "Before");
}

TEST_F(DocumentCollaborationServiceTest,
       escapedCompatibilityTransactionReportsRollbackFailureAndFencesDocument)
{
    auto* target = freecad_cast<FeatureTest*>(_target);
    ASSERT_NE(target, nullptr);
    CollaborationCompatibilityMutation mutation;

    const auto result =
        _document->collaborationService().commitCompatibilityMutationWithPostcondition(
            std::move(mutation),
            [&] {
                target->Label.setValue("Irreversibly committed");
                ASSERT_TRUE(Internal::DocumentStructuralCompatibilityTestAccess::
                                commitCoordinatorTransaction(*_document));
            },
            [] { return true; });

    EXPECT_EQ(result.status, DocumentCommitStatus::RollbackFailed);
    EXPECT_FALSE(result.committed());
    EXPECT_EQ(target->Label.getStrValue(), "Irreversibly committed");

    bool followupApplied = false;
    CollaborationCompatibilityMutation followup;
    const auto rejected =
        _document->collaborationService().commitCompatibilityMutationWithPostcondition(
            std::move(followup),
            [&] { followupApplied = true; },
            [] { return true; });
    EXPECT_EQ(rejected.status, DocumentCommitStatus::RollbackFailed);
    EXPECT_FALSE(followupApplied);
}

TEST_F(DocumentCollaborationServiceTest, sessionsAreAdvisoryAndCancellable)
{
    const auto status = _document->collaborationService().sessionStatus(_session.sessionId());
    ASSERT_TRUE(status.has_value());
    EXPECT_EQ(status->actorId(), "actor-a");
    EXPECT_EQ(status->status(), EditSessionStatus::Active);

    EXPECT_TRUE(_document->collaborationService().cancelEdit(_session.sessionId(), "done"));
    const auto cancelled =
        _document->collaborationService().sessionStatus(_session.sessionId());
    ASSERT_TRUE(cancelled.has_value());
    EXPECT_EQ(cancelled->status(), EditSessionStatus::Cancelled);
    EXPECT_EQ(cancelled->cancellationReason(), std::optional<std::string>("done"));
}

TEST_F(DocumentCollaborationServiceTest, onlyIdleSessionsAreDiscarded)
{
    auto& service = _document->collaborationService();
    EXPECT_FALSE(service.discardUnadoptedEditSession({}));
    EXPECT_FALSE(service.discardUnadoptedEditSession("no-such-session"));

    const auto idle = service.beginEditSession("actor-b");
    const auto executionId = service.prepareEditAsync(
        _session.sessionId(), "pending", detachedIntent("After"), "native-detached-test");
    ASSERT_TRUE(service.preparedEditStatus(executionId).has_value());

    // A preparation still refers to the first session, so only the idle one goes.
    EXPECT_FALSE(service.discardUnadoptedEditSession(_session.sessionId()));
    EXPECT_TRUE(service.sessionStatus(_session.sessionId()).has_value());
    EXPECT_TRUE(service.discardUnadoptedEditSession(idle.sessionId()));
    EXPECT_FALSE(service.sessionStatus(idle.sessionId()).has_value());
    EXPECT_FALSE(service.discardUnadoptedEditSession(idle.sessionId()));
}

TEST_F(DocumentCollaborationServiceTest, dirtyLiveDocumentKeepsStatusAndCancellationAvailable)
{
    const auto executionId = _document->collaborationService().prepareEditAsync(
        _session.sessionId(),
        "dirty-live-status",
        detachedIntent("After"),
        "native-detached-test");
    _target->touch();

    EXPECT_TRUE(_document->collaborationService()
                    .sessionStatus(_session.sessionId())
                    .has_value());
    EXPECT_TRUE(_document->collaborationService()
                    .preparedEditStatus(executionId)
                    .has_value());
    EXPECT_TRUE(_document->collaborationService().cancelEdit(
        _session.sessionId(), "dirty document cancellation"));
}

TEST_F(DocumentCollaborationServiceTest,
       asyncPreparationAppliesExpectedRevisionFenceAndRejectsMalformedFences)
{
    auto& service = _document->collaborationService();
    const auto modelKey = DocumentRevisionKey::objectModel("Target");
    const auto current = _document->collaborationRevisions().current(modelKey);
    const std::vector<DocumentRevisionObservation> fence {
        {modelKey, current + 7}};

    const auto executionId = service.prepareEditAsync(
        _session.sessionId(),
        "fenced-async-preparation",
        detachedIntent("After"),
        "native-detached-fence-test",
        fence);
    std::optional<PreparedEditExecutionSnapshot> status;
    const auto deadline = std::chrono::steady_clock::now() + tests::scaledTimeout(std::chrono::seconds(5));
    do {
        status = service.preparedEditStatus(executionId);
        if (status && status->status == PreparedEditExecutionStatus::Completed) {
            break;
        }
        std::this_thread::yield();
    } while (std::chrono::steady_clock::now() < deadline);
    ASSERT_TRUE(status.has_value());
    ASSERT_EQ(status->status, PreparedEditExecutionStatus::Completed);

    auto result = service.takePreparedEdit(_session.sessionId(), executionId);
    ASSERT_TRUE(result.has_value());
    ASSERT_EQ(result->status, PreparedEditExecutionStatus::Completed);
    ASSERT_NE(result->preparedEdit, nullptr);
    const auto& expected = result->preparedEdit->expectedRevisions();
    const auto found = std::find_if(
        expected.begin(), expected.end(), [&](const auto& observation) {
            return observation.key == modelKey;
        });
    ASSERT_NE(found, expected.end());
    EXPECT_EQ(found->revision, current + 7);

    const std::vector<DocumentRevisionObservation> invalid {
        {DocumentRevisionKey::objectProperty("Target", ""), 1}};
    EXPECT_THROW(static_cast<void>(service.prepareEditAsync(
                     _session.sessionId(),
                     "invalid-fence-preparation",
                     detachedIntent("After"),
                     "native-detached-fence-test",
                     invalid)),
                 std::invalid_argument);

    const std::vector<DocumentRevisionObservation> duplicate {
        {modelKey, current}, {modelKey, current + 1}};
    EXPECT_THROW(static_cast<void>(service.prepareEditAsync(
                     _session.sessionId(),
                     "duplicate-fence-preparation",
                     detachedIntent("After"),
                     "native-detached-fence-test",
                     duplicate)),
                 std::invalid_argument);
}

TEST_F(DocumentCollaborationServiceTest, rejectsUnregisteredIntentBeforePreparation)
{
    CollaborativeOperationIntent spoofed;
    spoofed.operationType = "Part.CollaborativeBoolean";
    spoofed.arguments = {{"object", "Target"}};
    EXPECT_THROW(static_cast<void>(_document->collaborationService().prepareEdit(
                     _session.sessionId(), "spoof", spoofed, "untrusted-client")),
                 std::invalid_argument);
}

TEST_F(DocumentCollaborationServiceTest, snapshotIsCanonicalAndPointerFree)
{
    const auto snapshot = _document->collaborationService().snapshotForEdit(
        _session.sessionId(),
        {DocumentRevisionKey::objectModel("Target"),
         DocumentRevisionKey::objectExistence("Target")});
    EXPECT_EQ(snapshot.sessionId, _session.sessionId());
    EXPECT_EQ(snapshot.documentInstanceId, _session.documentInstanceId());
    ASSERT_EQ(snapshot.revisions.size(), 2U);
    EXPECT_LT(snapshot.revisions[0].key, snapshot.revisions[1].key);
}

TEST_F(DocumentCollaborationServiceTest, closeDrainsPostSubmitRegistrationGap)
{
    HookBarrier barrier;
    Internal::DocumentCollaborationServiceTestAccess::setPostSubmitHook(
        &HookBarrier::invoke);
    Internal::DocumentCollaborationServiceTestAccess::setPostMarkClosingHook(
        &HookBarrier::releaseActive);
    auto preparationFuture = std::async(std::launch::async, [&] {
        return _document->collaborationService().prepareEditAsync(
            _session.sessionId(),
            "registration-lifecycle-pin",
            detachedIntent("After"),
            "native-detached-test");
    });
    const bool hookEntered = barrier.waitUntilEntered();
    EXPECT_TRUE(hookEntered);
    if (!hookEntered) {
        barrier.release();
        static_cast<void>(preparationFuture.get());
        Internal::DocumentCollaborationServiceTestAccess::setPostSubmitHook(nullptr);
        Internal::DocumentCollaborationServiceTestAccess::setPostMarkClosingHook(nullptr);
        return;
    }

    bool closeResult = true;
    std::thread closeThread([&] {
        closeResult = App::GetApplication().closeDocument(_documentName.c_str());
    });
    closeThread.join();
    Internal::DocumentCollaborationServiceTestAccess::setPostSubmitHook(nullptr);
    Internal::DocumentCollaborationServiceTestAccess::setPostMarkClosingHook(nullptr);

    EXPECT_TRUE(closeResult);
    static_cast<void>(preparationFuture.get());
    if (closeResult) {
        _document = nullptr;
    }
}

TEST_F(DocumentCollaborationServiceTest, queuedDispatchPinsDocumentBeforeOwnerCallback)
{
    // Install MainThreadSignal hooks so the test thread is treated as the GUI
    // owner: close must reject while a collaboration admission is held.
    // prepareEditAsync hops through the document execution lane; use the
    // post-submit hook as the pin barrier instead of waiting for a
    // MainThreadSignal queue that the lane path never fills.
    HookBarrier barrier;
    Internal::DocumentCollaborationServiceTestAccess::setPostSubmitHook(
        &HookBarrier::invoke);
    auto preparationFuture = std::async(std::launch::async, [&] {
        return _document->collaborationService().prepareEditAsync(
            _session.sessionId(),
            "queued-dispatch-lifecycle-pin",
            detachedIntent("After"),
            "native-detached-test");
    });
    const bool hookEntered = barrier.waitUntilEntered();
    EXPECT_TRUE(hookEntered);
    if (!hookEntered) {
        barrier.release();
        static_cast<void>(preparationFuture.get());
        Internal::DocumentCollaborationServiceTestAccess::setPostSubmitHook(nullptr);
        return;
    }

    {
        BlockingTestDispatcher dispatcher;
        EXPECT_FALSE(App::GetApplication().closeDocument(_documentName.c_str()));
    }

    barrier.release();
    Internal::DocumentCollaborationServiceTestAccess::setPostSubmitHook(nullptr);
    const auto executionId = preparationFuture.get();
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    std::optional<PreparedEditExecutionSnapshot> status;
    do {
        status = _document->collaborationService().preparedEditStatus(executionId);
        if (status && status->status == PreparedEditExecutionStatus::Completed) {
            break;
        }
        std::this_thread::yield();
    } while (std::chrono::steady_clock::now() < deadline);
    ASSERT_TRUE(status.has_value());
    ASSERT_EQ(status->status, PreparedEditExecutionStatus::Completed);

    auto result = _document->collaborationService().takePreparedEdit(
        _session.sessionId(), executionId);
    ASSERT_TRUE(result.has_value());
    EXPECT_EQ(result->status, PreparedEditExecutionStatus::Completed);
    EXPECT_NE(result->preparedEdit, nullptr);
}

TEST_F(DocumentCollaborationServiceTest, closeDrainsSessionCancellationGap)
{
    HookBarrier barrier;
    Internal::DocumentCollaborationServiceTestAccess::setPostCancelSessionHook(
        &HookBarrier::invoke);
    Internal::DocumentCollaborationServiceTestAccess::setPostMarkClosingHook(
        &HookBarrier::releaseActive);
    auto cancellation = std::async(std::launch::async, [&] {
        return _document->collaborationService().cancelEdit(
            _session.sessionId(), "cancel lifecycle gap");
    });
    const bool hookEntered = barrier.waitUntilEntered();
    EXPECT_TRUE(hookEntered);
    if (!hookEntered) {
        barrier.release();
        static_cast<void>(cancellation.get());
        Internal::DocumentCollaborationServiceTestAccess::setPostCancelSessionHook(nullptr);
        Internal::DocumentCollaborationServiceTestAccess::setPostMarkClosingHook(nullptr);
        return;
    }

    const bool closed = App::GetApplication().closeDocument(_documentName.c_str());
    EXPECT_TRUE(cancellation.get());
    Internal::DocumentCollaborationServiceTestAccess::setPostCancelSessionHook(nullptr);
    Internal::DocumentCollaborationServiceTestAccess::setPostMarkClosingHook(nullptr);
    EXPECT_TRUE(closed);
    if (closed) {
        _document = nullptr;
    }
}


TEST_F(DocumentCollaborationServiceTest, PythonCloseReleasesGilWhileDrainingAdmittedLifecyclePin)
{
    const auto oldStyle = GTEST_FLAG_GET(death_test_style);
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    EXPECT_EXIT({
        using namespace std::chrono_literals;
        std::mutex watchdogMutex; std::condition_variable watchdogChanged; bool done = false;
        std::thread watchdog([&] {
            std::unique_lock lock(watchdogMutex);
            if (!watchdogChanged.wait_for(lock, tests::scaledTimeout(20s), [&] { return done; })) std::_Exit(91);
        });
        if (!Py_IsInitialized() || MainThreadSignalConfig::hasHooks()) std::_Exit(92);
        // The existing self-pin rule still refuses rather than waiting on itself.
        {
            auto pin = Internal::DocumentCollaborationServiceTestAccess::pinDocumentAccess(
                _document->collaborationService());
            Base::PyGILStateLocker gil;
            if (!pin || App::GetApplication().closeDocument(_documentName.c_str())) std::_Exit(93);
            if (App::GetApplication().getDocument(_documentName.c_str()) != _document) std::_Exit(94);
        }
        HookBarrier markedClosing;
        Internal::DocumentCollaborationServiceTestAccess::setPostMarkClosingHook(&HookBarrier::invoke);
        std::promise<void> entered;
        std::promise<void> requestPython;
        auto enteredFuture = entered.get_future();
        auto pythonRequested = requestPython.get_future();
        auto* service = &_document->collaborationService();
        std::thread pinOwner([&] {
            auto pin = Internal::DocumentCollaborationServiceTestAccess::pinDocumentAccess(*service);
            if (!pin) std::_Exit(95);
            entered.set_value();
            pythonRequested.wait();
            // The close owns the GIL until it enters its lifetime drain.
            Base::PyGILStateLocker gil;
            if (!PyGILState_Check()) std::_Exit(96);
        });
        std::optional<Base::PyGILStateRelease> mainGil;
        if (PyGILState_Check()) mainGil.emplace();
        if (enteredFuture.wait_for(tests::scaledTimeout(5s)) != std::future_status::ready) std::_Exit(97);
        const std::string script = "import FreeCAD\nFreeCAD.closeDocument('" + _documentName + "')\n";
        auto closing = std::async(std::launch::async, [&] {
            Base::PyGILStateLocker gil;
            try { Base::Interpreter().runString(script.c_str()); return true; }
            catch (...) { return false; }
        });
        if (!markedClosing.waitUntilEntered(5s)) std::_Exit(98);
        requestPython.set_value();
        markedClosing.release();
        if (closing.wait_for(tests::scaledTimeout(5s)) != std::future_status::ready || !closing.get()) std::_Exit(99);
        pinOwner.join();
        Internal::DocumentCollaborationServiceTestAccess::setPostMarkClosingHook(nullptr);
        mainGil.reset();
        if (App::GetApplication().getDocument(_documentName.c_str())) std::_Exit(100);
        { std::lock_guard lock(watchdogMutex); done = true; }
        watchdogChanged.notify_all(); watchdog.join();
        std::_Exit(0);
    }, ::testing::ExitedWithCode(0), "");
    GTEST_FLAG_SET(death_test_style, oldStyle);
}

TEST_F(DocumentCollaborationServiceTest, closeDrainsResultCollectionGap)
{
    const auto executionId = _document->collaborationService().prepareEditAsync(
        _session.sessionId(),
        "collection-lifecycle-pin",
        detachedIntent("After"),
        "native-detached-test");
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    std::optional<PreparedEditExecutionSnapshot> status;
    do {
        status = _document->collaborationService().preparedEditStatus(executionId);
        if (status && status->status == PreparedEditExecutionStatus::Completed) {
            break;
        }
        std::this_thread::yield();
    } while (std::chrono::steady_clock::now() < deadline);
    ASSERT_TRUE(status.has_value());
    ASSERT_EQ(status->status, PreparedEditExecutionStatus::Completed);

    HookBarrier barrier;
    Internal::DocumentCollaborationServiceTestAccess::setPostTakeResultHook(
        &HookBarrier::invoke);
    Internal::DocumentCollaborationServiceTestAccess::setPostMarkClosingHook(
        &HookBarrier::releaseActive);
    bool hookEntered = false;
    bool closeResult = true;
    std::thread closeThread([&] {
        hookEntered = barrier.waitUntilEntered();
        if (hookEntered) {
            closeResult = App::GetApplication().closeDocument(_documentName.c_str());
        }
    });
    auto result = _document->collaborationService().takePreparedEdit(
        _session.sessionId(), executionId);
    closeThread.join();
    Internal::DocumentCollaborationServiceTestAccess::setPostTakeResultHook(nullptr);
    Internal::DocumentCollaborationServiceTestAccess::setPostMarkClosingHook(nullptr);

    EXPECT_TRUE(hookEntered);
    EXPECT_TRUE(closeResult);
    ASSERT_TRUE(result.has_value());
    EXPECT_EQ(result->status, PreparedEditExecutionStatus::Cancelled);
    EXPECT_EQ(result->preparedEdit, nullptr);
    if (closeResult) {
        _document = nullptr;
    }
}

TEST_F(DocumentCollaborationServiceTest, closeDrainsStatusAndCancellationAdmittedAfterClosing)
{
    HookBarrier closeAfterMarking;
    CountedHookBarrier admittedCalls(2);
    Internal::DocumentCollaborationServiceTestAccess::setPostMarkClosingHook(
        &HookBarrier::invoke);

    auto close = std::async(std::launch::async, [&] {
        return App::GetApplication().closeDocument(_documentName.c_str());
    });
    const bool closeMarked = closeAfterMarking.waitUntilEntered();

    Internal::DocumentCollaborationServiceTestAccess::setPostLifecycleAdmissionHook(
        &CountedHookBarrier::invoke);
    auto status = std::async(std::launch::async, [&] {
        return _document->collaborationService().sessionStatus(_session.sessionId());
    });
    auto cancellation = std::async(std::launch::async, [&] {
        return _document->collaborationService().cancelEdit(
            _session.sessionId(), "closing rejection");
    });
    const bool callsAdmitted = admittedCalls.waitUntilExpected();

    admittedCalls.release();
    closeAfterMarking.release();
    Internal::DocumentCollaborationServiceTestAccess::setPostLifecycleAdmissionHook(nullptr);
    Internal::DocumentCollaborationServiceTestAccess::setPostMarkClosingHook(nullptr);

    EXPECT_TRUE(closeMarked);
    EXPECT_TRUE(callsAdmitted);
    ASSERT_EQ(status.wait_for(std::chrono::seconds(2)), std::future_status::ready);
    ASSERT_EQ(cancellation.wait_for(std::chrono::seconds(2)), std::future_status::ready);
    EXPECT_FALSE(status.get().has_value());
    EXPECT_FALSE(cancellation.get());
    ASSERT_EQ(close.wait_for(std::chrono::seconds(2)), std::future_status::ready);
    const bool closed = close.get();
    EXPECT_TRUE(closed);
    if (closed) {
        _document = nullptr;
    }
}

TEST_F(DocumentCollaborationServiceTest, callsStartedAfterSealRejectWithoutTouchingDocument)
{
    auto* service = &_document->collaborationService();
    HookBarrier afterDrain;
    Internal::DocumentCollaborationServiceTestAccess::setPostAccessDrainHook(
        &HookBarrier::invoke);
    auto close = std::async(std::launch::async, [&] {
        return App::GetApplication().closeDocument(_documentName.c_str());
    });
    const bool drained = afterDrain.waitUntilEntered();

    auto status = std::async(std::launch::async, [&] {
        return service->sessionStatus(_session.sessionId());
    });
    auto cancellation = std::async(std::launch::async, [&] {
        return service->cancelEdit(_session.sessionId(), "sealed rejection");
    });
    auto discard = std::async(std::launch::async, [&] {
        return service->discardUnadoptedEditSession(_session.sessionId());
    });

    const bool statusReady =
        status.wait_for(std::chrono::seconds(2)) == std::future_status::ready;
    const bool cancellationReady =
        cancellation.wait_for(std::chrono::seconds(2)) == std::future_status::ready;
    const bool discardReady =
        discard.wait_for(std::chrono::seconds(2)) == std::future_status::ready;
    afterDrain.release();
    Internal::DocumentCollaborationServiceTestAccess::setPostAccessDrainHook(nullptr);

    EXPECT_TRUE(drained);
    EXPECT_TRUE(statusReady);
    EXPECT_TRUE(cancellationReady);
    EXPECT_TRUE(discardReady);
    if (statusReady) {
        EXPECT_FALSE(status.get().has_value());
    }
    if (cancellationReady) {
        EXPECT_FALSE(cancellation.get());
    }
    if (discardReady) {
        EXPECT_FALSE(discard.get());
    }
    ASSERT_EQ(close.wait_for(std::chrono::seconds(2)), std::future_status::ready);
    const bool closed = close.get();
    EXPECT_TRUE(closed);
    if (closed) {
        _document = nullptr;
    }
}

TEST_F(DocumentCollaborationServiceTest, closeDropsQueuedDispatchHeldByCollaborationPin)
{
    auto* lane = _document->executionLane();
    ASSERT_NE(lane, nullptr);
    const auto lanePin = lane->shared_from_this();

    HookBarrier blockerBarrier;
    auto blockerFuture = lanePin->postToOwner([] { HookBarrier::invoke(); });
    ASSERT_TRUE(blockerBarrier.waitUntilEntered());

    struct WorkerState
    {
        std::mutex mutex;
        std::condition_variable cv;
        bool queued {false};
    };
    auto workerState = std::make_shared<WorkerState>();
    std::atomic<bool> workerTaskRan {false};
    std::atomic<bool> workerPromiseBroken {false};

    auto workerFuture = std::async(std::launch::async, [&] {
        auto lifecyclePin = Internal::DocumentCollaborationServiceTestAccess::pinDocumentAccess(
            _document->collaborationService()
        );
        if (!lifecyclePin) {
            return false;
        }
        auto queuedFuture = lanePin->postToOwner([&workerTaskRan] {
            workerTaskRan.store(true, std::memory_order_release);
        });
        {
            std::lock_guard lock(workerState->mutex);
            workerState->queued = true;
        }
        workerState->cv.notify_all();
        try {
            queuedFuture.get();
        }
        catch (const std::future_error&) {
            workerPromiseBroken.store(true, std::memory_order_release);
        }
        return true;
    });

    {
        std::unique_lock lock(workerState->mutex);
        ASSERT_TRUE(workerState->cv.wait_for(lock, std::chrono::seconds(2), [&] {
            return workerState->queued;
        }));
    }

    Internal::DocumentCollaborationServiceTestAccess::setPostMarkClosingHook(
        &HookBarrier::releaseActive
    );
    auto closeFuture = std::async(std::launch::async, [&] {
        return App::GetApplication().closeDocument(_documentName.c_str());
    });

    const auto closeStatus = closeFuture.wait_for(std::chrono::seconds(2));
    if (closeStatus != std::future_status::ready) {
        blockerBarrier.release();
        lanePin->cancelApplicationClose();
    }

    const auto blockerStatus = blockerFuture.wait_for(std::chrono::seconds(2));
    const auto workerStatus = workerFuture.wait_for(std::chrono::seconds(2));
    const auto finalCloseStatus = closeStatus == std::future_status::ready
        ? closeStatus
        : closeFuture.wait_for(std::chrono::seconds(2));

    Internal::DocumentCollaborationServiceTestAccess::setPostMarkClosingHook(nullptr);

    EXPECT_EQ(closeStatus, std::future_status::ready)
        << "closeDocument deadlocked waiting for activeAccesses == 0 while a pinned "
           "worker waited on a parked queued dispatch task";
    ASSERT_EQ(blockerStatus, std::future_status::ready);
    ASSERT_EQ(workerStatus, std::future_status::ready);
    ASSERT_EQ(finalCloseStatus, std::future_status::ready);

    blockerFuture.get();
    EXPECT_TRUE(workerFuture.get());
    const bool closed = closeFuture.get();
    EXPECT_TRUE(closed);
    if (closed) {
        _document = nullptr;
    }
    EXPECT_FALSE(workerTaskRan.load(std::memory_order_acquire));
    EXPECT_TRUE(workerPromiseBroken.load(std::memory_order_acquire));
}

namespace
{

constexpr const char* kIsolatedTestModeEnv = "FREECAD_L1C_ISOLATED_MODE";

template<typename Fn>
class ScopeExit
{
public:
    explicit ScopeExit(Fn fn)
        : _fn(std::move(fn))
    {}

    ~ScopeExit()
    {
        if (_active) {
            _fn();
        }
    }

    ScopeExit(const ScopeExit&) = delete;
    ScopeExit& operator=(const ScopeExit&) = delete;

    void runNow()
    {
        if (_active) {
            _active = false;
            _fn();
        }
    }

private:
    Fn _fn;
    bool _active {true};
};

class BoundedHookBarrier
{
public:
    explicit BoundedHookBarrier(std::chrono::milliseconds waitTimeout = std::chrono::seconds(5))
        : _state(std::make_shared<State>(tests::scaledTimeout(waitTimeout)))
    {
        std::lock_guard lock(activeMutex());
        activeState() = _state;
    }

    ~BoundedHookBarrier()
    {
        deactivate();
        release();
    }

    BoundedHookBarrier(const BoundedHookBarrier&) = delete;
    BoundedHookBarrier& operator=(const BoundedHookBarrier&) = delete;

    static void invoke()
    {
        std::shared_ptr<State> state;
        {
            std::lock_guard lock(activeMutex());
            state = activeState();
        }
        if (!state) {
            return;
        }
        std::unique_lock lock(state->mutex);
        state->entered = true;
        state->changed.notify_all();
        if (!state->changed.wait_for(lock, state->waitTimeout, [&] { return state->released; })) {
            state->timedOut = true;
        }
    }

    [[nodiscard]] bool waitUntilEntered(std::chrono::milliseconds timeout = std::chrono::seconds(5)) const
    {
        std::unique_lock lock(_state->mutex);
        return _state->changed.wait_for(lock, tests::scaledTimeout(timeout), [&] {
            return _state->entered;
        });
    }

    void release()
    {
        {
            std::lock_guard lock(_state->mutex);
            _state->released = true;
        }
        _state->changed.notify_all();
    }

    void deactivate()
    {
        std::lock_guard lock(activeMutex());
        if (activeState() == _state) {
            activeState().reset();
        }
    }

    [[nodiscard]] bool entered() const
    {
        std::lock_guard lock(_state->mutex);
        return _state->entered;
    }

    [[nodiscard]] bool timedOut() const
    {
        std::lock_guard lock(_state->mutex);
        return _state->timedOut;
    }

private:
    struct State
    {
        explicit State(std::chrono::milliseconds timeout)
            : waitTimeout(timeout)
        {}

        const std::chrono::milliseconds waitTimeout;
        std::mutex mutex;
        std::condition_variable changed;
        bool entered {false};
        bool released {false};
        bool timedOut {false};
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

    std::shared_ptr<State> _state;
};

class ScopedGuiTestDispatcher
{
public:
    ScopedGuiTestDispatcher()
        : _state(std::make_shared<State>(std::this_thread::get_id()))
    {
        {
            std::lock_guard lock(activeMutex());
            activeState() = _state;
        }
        MainThreadSignalConfig::setHooks(&isMain, &invoke);
        MainThreadSignalConfig::setServiceHook(&service);
    }

    ~ScopedGuiTestDispatcher()
    {
        MainThreadSignalConfig::setServiceHook(nullptr);
        MainThreadSignalConfig::setHooks(nullptr, nullptr);
        {
            std::lock_guard lock(activeMutex());
            if (activeState() == _state) {
                activeState().reset();
            }
        }
        std::deque<std::shared_ptr<Task>> remaining;
        {
            std::lock_guard lock(_state->mutex);
            _state->stopped = true;
            remaining.swap(_state->tasks);
        }
        _state->changed.notify_all();
        for (const auto& task : remaining) {
            {
                std::lock_guard lock(task->mutex);
                task->done = true;
            }
            task->changed.notify_all();
        }
    }

    ScopedGuiTestDispatcher(const ScopedGuiTestDispatcher&) = delete;
    ScopedGuiTestDispatcher& operator=(const ScopedGuiTestDispatcher&) = delete;

    [[nodiscard]] bool invokeTimedOut() const
    {
        std::lock_guard lock(_state->mutex);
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
        std::lock_guard lock(activeMutex());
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
        if (!task->changed.wait_for(lock, std::chrono::seconds(5), [&] { return task->done; })) {
            std::lock_guard stateLock(state->mutex);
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
            std::unique_lock lock(state->mutex);
            if (state->tasks.empty() && !state->stopped) {
                state->changed.wait_for(lock, maxWait, [&] {
                    return !state->tasks.empty() || state->stopped;
                });
            }
            ready.swap(state->tasks);
        }
        for (const auto& task : ready) {
            ScopeExit markDone([&task] {
                {
                    std::lock_guard lock(task->mutex);
                    task->done = true;
                }
                task->changed.notify_all();
            });
            MainThreadSignalConfig::BlockingInvokeScope blockingScope;
            task->callback();
        }
    }

    std::shared_ptr<State> _state;
};

constexpr bool kIsolatedSubprocessSupported = (FREECAD_TEST_HAS_POSIX_ISOLATION != 0);

[[nodiscard]] bool isIsolatedChildMode(const char* expectedMode)
{
    if (!kIsolatedSubprocessSupported) {
        return false;
    }
    const char* current = std::getenv(kIsolatedTestModeEnv);
    return current != nullptr && std::string_view(current) == expectedMode;
}

[[noreturn]] void terminateIsolatedChildOnTimeout(const std::string& message)
{
    std::cerr << message << "\n" << std::flush;
    std::cout << std::flush;
#if FREECAD_TEST_HAS_POSIX_ISOLATION
    ::_exit(2);
#else
    // Unreachable: unsupported platforms GTEST_SKIP before entering isolated test bodies.
    std::abort();
#endif
}

struct IsolatedSubprocessResult
{
    bool supported {false};
    bool started {false};
    bool timedOut {false};
    bool exitedNormally {false};
    int exitCode {-1};
    int termSignal {0};
    std::string output;
    std::string startError;
};

#if FREECAD_TEST_HAS_POSIX_ISOLATION
[[nodiscard]] std::string resolveCurrentExecutablePath(std::string& error)
{
# if defined(__linux__)
    std::string buffer(1024, '\0');
    for (;;) {
        const ssize_t exeLen = ::readlink("/proc/self/exe", buffer.data(), buffer.size());
        if (exeLen <= 0) {
            error = "readlink(/proc/self/exe) failed: "
                + std::string(exeLen < 0 ? std::strerror(errno) : "empty path");
            return {};
        }
        if (static_cast<std::size_t>(exeLen) < buffer.size()) {
            buffer.resize(static_cast<std::size_t>(exeLen));
            return buffer;
        }
        if (buffer.size() >= (1U << 20)) {
            error = "readlink(/proc/self/exe) exceeded maximum path buffer size";
            return {};
        }
        buffer.resize(buffer.size() * 2);
    }
# elif defined(__APPLE__)
    std::uint32_t size = 0;
    ::_NSGetExecutablePath(nullptr, &size);
    if (size == 0) {
        error = "_NSGetExecutablePath returned empty buffer size";
        return {};
    }
    std::string buffer(size, '\0');
    if (::_NSGetExecutablePath(buffer.data(), &size) != 0) {
        error = "_NSGetExecutablePath failed";
        return {};
    }
    std::error_code ec;
    const auto canonical = std::filesystem::weakly_canonical(std::filesystem::path(buffer.c_str()), ec);
    if (!ec && !canonical.empty()) {
        return canonical.string();
    }
    return std::string(buffer.c_str());
# endif
}

[[nodiscard]] char** currentProcessEnvironment()
{
# if defined(__APPLE__)
    char*** envPtr = ::_NSGetEnviron();
    return envPtr != nullptr ? *envPtr : nullptr;
# else
    return environ;
# endif
}

// With a startMarker the timeout begins when the child has printed it, so that a slow start of the
// child on a loaded machine does not use up the time.
[[nodiscard]] IsolatedSubprocessResult runIsolatedSubprocess(
    const std::string& testFilter,
    const std::string& modeValue,
    const std::chrono::milliseconds timeout,
    const std::string& startMarker = {}
)
{
    IsolatedSubprocessResult result;
    result.supported = true;

    std::string exePath = resolveCurrentExecutablePath(result.startError);
    if (exePath.empty()) {
        return result;
    }

    int pipeFds[2] {-1, -1};
    if (::pipe(pipeFds) != 0) {
        result.startError = "pipe() failed: " + std::string(std::strerror(errno));
        return result;
    }
    ScopeExit closePipes([&pipeFds] {
        if (pipeFds[0] >= 0) {
            ::close(pipeFds[0]);
            pipeFds[0] = -1;
        }
        if (pipeFds[1] >= 0) {
            ::close(pipeFds[1]);
            pipeFds[1] = -1;
        }
    });
    static_cast<void>(::fcntl(pipeFds[0], F_SETFD, FD_CLOEXEC));
    static_cast<void>(::fcntl(pipeFds[1], F_SETFD, FD_CLOEXEC));
    const int readFlags = ::fcntl(pipeFds[0], F_GETFL, 0);
    if (readFlags >= 0) {
        static_cast<void>(::fcntl(pipeFds[0], F_SETFL, readFlags | O_NONBLOCK));
    }

    posix_spawn_file_actions_t actions;
    if (const int rc = ::posix_spawn_file_actions_init(&actions); rc != 0) {
        result.startError = "posix_spawn_file_actions_init failed: " + std::string(std::strerror(rc));
        return result;
    }
    ScopeExit destroyActions([&actions] { ::posix_spawn_file_actions_destroy(&actions); });
    ::posix_spawn_file_actions_adddup2(&actions, pipeFds[1], STDOUT_FILENO);
    ::posix_spawn_file_actions_adddup2(&actions, pipeFds[1], STDERR_FILENO);
    ::posix_spawn_file_actions_addclose(&actions, pipeFds[0]);
    ::posix_spawn_file_actions_addclose(&actions, pipeFds[1]);

    posix_spawnattr_t attr;
    if (const int rc = ::posix_spawnattr_init(&attr); rc != 0) {
        result.startError = "posix_spawnattr_init failed: " + std::string(std::strerror(rc));
        return result;
    }
    ScopeExit destroyAttr([&attr] { ::posix_spawnattr_destroy(&attr); });
    ::posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETPGROUP);
    ::posix_spawnattr_setpgroup(&attr, 0);

    std::string filterArg = "--gtest_filter=" + testFilter;
    std::string colorArg = "--gtest_color=no";
    // The child reads its mode from the environment. The argument only shows the mode in the
    // command line, where freecad-valgrind.sh selects children by it.
    std::string modeArg = "--isolated-mode=" + modeValue;
    char* argv[]
        = {exePath.data(), filterArg.data(), colorArg.data(), modeArg.data(), nullptr};

    const std::string modePrefix = std::string(kIsolatedTestModeEnv) + "=";
    std::vector<std::string> envStorage;
    if (char** env = currentProcessEnvironment(); env != nullptr) {
        for (char** entry = env; *entry != nullptr; ++entry) {
            std::string item(*entry);
            if (item.rfind(modePrefix, 0) != 0) {
                envStorage.push_back(std::move(item));
            }
        }
    }
    envStorage.push_back(modePrefix + modeValue);
    std::vector<char*> envp;
    envp.reserve(envStorage.size() + 1);
    for (auto& entry : envStorage) {
        envp.push_back(entry.data());
    }
    envp.push_back(nullptr);

    pid_t pid = -1;
    const int spawnRc = ::posix_spawn(&pid, exePath.c_str(), &actions, &attr, argv, envp.data());
    ::close(pipeFds[1]);
    pipeFds[1] = -1;
    if (spawnRc != 0) {
        result.startError = "posix_spawn failed: " + std::string(std::strerror(spawnRc));
        return result;
    }
    result.started = true;

    const auto drainPipe = [&](bool& pipeOpen) {
        char buf[4096];
        while (pipeOpen) {
            const ssize_t n = ::read(pipeFds[0], buf, sizeof(buf));
            if (n > 0) {
                result.output.append(buf, static_cast<std::size_t>(n));
            }
            else if (n == 0) {
                pipeOpen = false;
            }
            else if (errno == EINTR) {
                continue;
            }
            else {
                break;
            }
        }
    };

    bool waitingForStart = !startMarker.empty();
    auto deadline = std::chrono::steady_clock::now()
        + tests::scaledTimeout(waitingForStart ? std::chrono::seconds(60) : timeout);
    bool childReaped = false;
    bool pipeOpen = true;
    int status = 0;

    while (!childReaped) {
        const pid_t waited = ::waitpid(pid, &status, WNOHANG);
        if (waited == pid) {
            childReaped = true;
            break;
        }
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) {
            result.timedOut = true;
            break;
        }
        if (pipeOpen) {
            const auto remainingMs
                = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
            const int pollMs = static_cast<int>(std::clamp<long long>(remainingMs, 1, 50));
            pollfd pfd {pipeFds[0], POLLIN, 0};
            const int prc = ::poll(&pfd, 1, pollMs);
            if (prc > 0) {
                drainPipe(pipeOpen);
            }
            if (waitingForStart && result.output.find(startMarker) != std::string::npos) {
                waitingForStart = false;
                deadline = std::chrono::steady_clock::now() + tests::scaledTimeout(timeout);
            }
        }
        else {
            std::this_thread::yield();
        }
    }

    if (!childReaped) {
        ::kill(-pid, SIGKILL);
        ::kill(pid, SIGKILL);
        while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {
        }
    }
    drainPipe(pipeOpen);

    if (WIFEXITED(status)) {
        result.exitedNormally = true;
        result.exitCode = WEXITSTATUS(status);
    }
    else if (WIFSIGNALED(status)) {
        result.termSignal = WTERMSIG(status);
    }
    return result;
}
#else
[[nodiscard]] IsolatedSubprocessResult runIsolatedSubprocess(
    const std::string&,
    const std::string&,
    const std::chrono::milliseconds,
    const std::string& = {}
)
{
    IsolatedSubprocessResult result;
    result.supported = false;
    result.startError = "isolated subprocess execution is not supported on this platform (requires "
                        "Linux or macOS)";
    return result;
}
#endif

enum class IsolatedDispatchOutcome
{
    RunChildBody,
    CompletedInParent,
    UnsupportedPlatform,
};

template<typename Runner>
[[nodiscard]] IsolatedDispatchOutcome dispatchIsolatedSubprocessWithRunner(
    const char* testName,
    const char* modeValue,
    const std::chrono::milliseconds timeout,
    const bool allowChildMode,
    Runner&& runner,
    std::string* skipReason = nullptr
)
{
    if (allowChildMode && isIsolatedChildMode(modeValue)) {
        return IsolatedDispatchOutcome::RunChildBody;
    }
    const std::string filter = std::string("DocumentCollaborationServiceTest.") + testName;
    const auto result = runner(filter, modeValue, timeout);
    if (!result.supported) {
        if (skipReason != nullptr) {
            *skipReason = result.startError.empty()
                ? "isolated subprocess execution is not supported on this platform"
                : result.startError;
        }
        return IsolatedDispatchOutcome::UnsupportedPlatform;
    }
    EXPECT_TRUE(result.started) << "failed to launch isolated subprocess for " << filter << ": "
                                << result.startError;
    if (!result.started) {
        return IsolatedDispatchOutcome::CompletedInParent;
    }
    EXPECT_FALSE(result.timedOut) << "isolated subprocess for " << filter << " timed out after "
                                  << tests::scaledTimeout(timeout).count() << " ms:\n"
                                  << result.output;
    if (result.timedOut) {
        return IsolatedDispatchOutcome::CompletedInParent;
    }
    EXPECT_TRUE(result.exitedNormally) << "isolated subprocess for " << filter
                                       << " terminated by signal " << result.termSignal << ":\n"
                                       << result.output;
    if (result.exitedNormally) {
        EXPECT_EQ(result.exitCode, 0) << "isolated subprocess for " << filter
                                      << " failed (exit code " << result.exitCode << "):\n"
                                      << result.output;
    }
    return IsolatedDispatchOutcome::CompletedInParent;
}

[[nodiscard]] IsolatedDispatchOutcome dispatchIsolatedSubprocess(
    const char* testName,
    const char* modeValue,
    const std::chrono::milliseconds timeout,
    std::string* skipReason = nullptr
)
{
    return dispatchIsolatedSubprocessWithRunner(
        testName,
        modeValue,
        timeout,
        kIsolatedSubprocessSupported,
        [](const std::string& filter, const std::string& mode, const std::chrono::milliseconds limit) {
            return runIsolatedSubprocess(filter, mode, limit);
        },
        skipReason
    );
}

[[nodiscard]] bool closeDocumentBounded(
    const std::string& docName,
    const std::chrono::milliseconds timeout,
    const char* context
)
{
    auto closeFuture = std::async(std::launch::async, [docName] {
        return App::GetApplication().closeDocument(docName.c_str());
    });
    if (closeFuture.wait_for(tests::scaledTimeout(timeout)) != std::future_status::ready) {
        terminateIsolatedChildOnTimeout(
            std::string("[") + context + "] closeDocument timed out after "
            + std::to_string(timeout.count()) + " ms for " + docName
        );
    }
    return closeFuture.get();
}

}  // namespace

#define RUN_OR_SKIP_IN_ISOLATED_SUBPROCESS(testName, modeValue, timeout) \
    do { \
        std::string isolatedSkipReason; \
        const auto isolatedDispatch \
            = dispatchIsolatedSubprocess(testName, modeValue, timeout, &isolatedSkipReason); \
        if (isolatedDispatch == IsolatedDispatchOutcome::UnsupportedPlatform) { \
            GTEST_SKIP() << isolatedSkipReason; \
        } \
        if (isolatedDispatch == IsolatedDispatchOutcome::CompletedInParent) { \
            return; \
        } \
    } while (false)

TEST_F(DocumentCollaborationServiceTest, laneRecomputeStatusRejectsAfterLifetimeGateSealed)
{
    RUN_OR_SKIP_IN_ISOLATED_SUBPROCESS(
        "laneRecomputeStatusRejectsAfterLifetimeGateSealed",
        "laneRecomputeStatusRejectsAfterLifetimeGateSealed",
        std::chrono::seconds(15)
    );

    auto* lane = _document->executionLane();
    ASSERT_NE(lane, nullptr);
    const auto lanePin = lane->shared_from_this();

    DocumentRecomputeRequest request;
    request.coalescingKey = "lane-recompute-status-after-seal";
    const auto recomputeId = _document->recomputeCoordinator().submit(std::move(request));
    ASSERT_NE(recomputeId, 0U);
    ASSERT_TRUE(lanePin->recomputeStatus(recomputeId).has_value());

    BoundedHookBarrier afterDrain(std::chrono::seconds(5));
    ScopeExit restoreHook([&] {
        Internal::DocumentCollaborationServiceTestAccess::setPostAccessDrainHook(nullptr);
        afterDrain.deactivate();
        afterDrain.release();
    });
    Internal::DocumentCollaborationServiceTestAccess::setPostAccessDrainHook(
        &BoundedHookBarrier::invoke
    );
    auto close = std::async(std::launch::async, [&] {
        return App::GetApplication().closeDocument(_documentName.c_str());
    });
    ScopeExit releaseBeforeJoin([&] {
        Internal::DocumentCollaborationServiceTestAccess::setPostAccessDrainHook(nullptr);
        afterDrain.release();
    });

    const bool drained = afterDrain.waitUntilEntered(std::chrono::seconds(5));

    auto statusFuture = std::async(std::launch::async, [&] {
        return lanePin->recomputeStatus(recomputeId);
    });
    const bool statusReady = statusFuture.wait_for(std::chrono::seconds(5))
        == std::future_status::ready;

    releaseBeforeJoin.runNow();
    const bool closeReady = close.wait_for(std::chrono::seconds(5)) == std::future_status::ready;
    if (!statusReady || !closeReady) {
        terminateIsolatedChildOnTimeout(
            "laneRecomputeStatusRejectsAfterLifetimeGateSealed timed out waiting for worker "
            "(statusReady="
            + std::to_string(statusReady) + ", closeReady=" + std::to_string(closeReady) + ")"
        );
    }

    EXPECT_TRUE(drained);
    EXPECT_FALSE(afterDrain.timedOut()) << "post-access-drain hook timed out before release";
    EXPECT_FALSE(statusFuture.get().has_value())
        << "DocumentExecutionLane::recomputeStatus must reject after close sealed the "
           "collaboration lifetime gate";
    const bool closed = close.get();
    EXPECT_TRUE(closed);
    if (closed) {
        _document = nullptr;
    }
}

TEST_F(DocumentCollaborationServiceTest, cancelCommandPinsDocumentLifetimeAcrossClose)
{
    RUN_OR_SKIP_IN_ISOLATED_SUBPROCESS(
        "cancelCommandPinsDocumentLifetimeAcrossClose",
        "cancelCommandPinsDocumentLifetimeAcrossClose",
        std::chrono::seconds(15)
    );

    auto* lane = _document->executionLane();
    ASSERT_NE(lane, nullptr);
    const auto lanePin = lane->shared_from_this();

    struct OwnerGate
    {
        std::mutex mutex;
        std::condition_variable cv;
        bool entered {false};
        bool release {false};
        bool waitTimedOut {false};
    };
    auto ownerGate = std::make_shared<OwnerGate>();
    auto blockerFuture = lanePin->postToOwner([ownerGate] {
        {
            std::lock_guard lock(ownerGate->mutex);
            ownerGate->entered = true;
        }
        ownerGate->cv.notify_all();
        std::unique_lock lock(ownerGate->mutex);
        if (!ownerGate->cv.wait_for(lock, std::chrono::seconds(5), [&] {
                return ownerGate->release;
            })) {
            ownerGate->waitTimedOut = true;
        }
    });
    ScopeExit releaseOwnerGate([ownerGate] {
        {
            std::lock_guard lock(ownerGate->mutex);
            ownerGate->release = true;
        }
        ownerGate->cv.notify_all();
    });

    bool ownerEntered = false;
    {
        std::unique_lock lock(ownerGate->mutex);
        ownerEntered = ownerGate->cv.wait_for(lock, std::chrono::seconds(5), [&] {
            return ownerGate->entered;
        });
    }
    if (!ownerEntered) {
        releaseOwnerGate.runNow();
        if (blockerFuture.wait_for(std::chrono::seconds(5)) != std::future_status::ready) {
            terminateIsolatedChildOnTimeout(
                "cancelCommandPinsDocumentLifetimeAcrossClose: owner blocker never entered"
            );
        }
        blockerFuture.get();
        FAIL() << "owner blocker task did not enter within timeout";
    }

    auto docHandle = _document->executionHandle();
    DocumentCommand cmd;
    cmd.kind = DocumentCommandKind::Recompute;
    cmd.document = docHandle.identity();
    cmd.recompute = DocumentCommandRecomputePayload {};
    cmd.recompute->coalescingKey = "cancel-command-pin-across-close";
    const auto outcome = docHandle.trySubmit(std::move(cmd));
    if (outcome.result != DocumentCommandSubmitResult::Accepted) {
        releaseOwnerGate.runNow();
        if (blockerFuture.wait_for(std::chrono::seconds(5)) != std::future_status::ready) {
            terminateIsolatedChildOnTimeout(
                "cancelCommandPinsDocumentLifetimeAcrossClose: blocker stuck after submit failure"
            );
        }
        blockerFuture.get();
        FAIL() << "trySubmit did not accept recompute command";
    }
    DocumentCommandHandle commandHandle(outcome.commandId, docHandle.identity());

    struct CancelPinState
    {
        std::mutex mutex;
        std::condition_variable cv;
        std::atomic<std::thread::id> targetThread {};
        bool pinEntered {false};
        bool releasePin {false};
        bool pinWaitTimedOut {false};
        bool cancelFinished {false};
        bool closeIrrevocable {false};
    };
    static std::mutex activeCancelPinMutex;
    static std::shared_ptr<CancelPinState> activeCancelPinState;
    auto pinState = std::make_shared<CancelPinState>();
    {
        std::lock_guard lock(activeCancelPinMutex);
        activeCancelPinState = pinState;
    }

    ScopeExit restoreHooksAndState([pinState] {
        Internal::DocumentCollaborationServiceTestAccess::setPostLifecycleAdmissionHook(nullptr);
        Internal::DocumentCollaborationServiceTestAccess::setPostMarkClosingHook(nullptr);
        {
            std::lock_guard lock(activeCancelPinMutex);
            if (activeCancelPinState == pinState) {
                activeCancelPinState.reset();
            }
        }
        {
            std::lock_guard lock(pinState->mutex);
            pinState->releasePin = true;
        }
        pinState->cv.notify_all();
    });

    const auto pinHook = +[]() {
        std::shared_ptr<CancelPinState> state;
        {
            std::lock_guard lock(activeCancelPinMutex);
            state = activeCancelPinState;
        }
        if (!state
            || std::this_thread::get_id() != state->targetThread.load(std::memory_order_acquire)) {
            return;
        }
        std::unique_lock lock(state->mutex);
        state->pinEntered = true;
        state->cv.notify_all();
        if (!state->cv.wait_for(lock, std::chrono::seconds(5), [&] { return state->releasePin; })) {
            state->pinWaitTimedOut = true;
        }
    };
    const auto closingHook = +[]() {
        std::shared_ptr<CancelPinState> state;
        {
            std::lock_guard lock(activeCancelPinMutex);
            state = activeCancelPinState;
        }
        if (!state) {
            return;
        }
        {
            std::lock_guard lock(state->mutex);
            state->closeIrrevocable = true;
        }
        state->cv.notify_all();
    };

    Internal::DocumentCollaborationServiceTestAccess::setPostLifecycleAdmissionHook(pinHook);
    auto cancelFuture = std::async(std::launch::async, [&, pinState] {
        pinState->targetThread.store(std::this_thread::get_id(), std::memory_order_release);
        const bool cancelled = commandHandle.cancel("pinned-cancel");
        {
            std::lock_guard lock(pinState->mutex);
            pinState->cancelFinished = true;
        }
        pinState->cv.notify_all();
        return cancelled;
    });
    ScopeExit releasePinBeforeCancelJoin([pinState] {
        Internal::DocumentCollaborationServiceTestAccess::setPostLifecycleAdmissionHook(nullptr);
        Internal::DocumentCollaborationServiceTestAccess::setPostMarkClosingHook(nullptr);
        {
            std::lock_guard lock(pinState->mutex);
            pinState->releasePin = true;
        }
        pinState->cv.notify_all();
    });

    bool pinWaitSatisfied = false;
    bool pinEntered = false;
    {
        std::unique_lock lock(pinState->mutex);
        pinWaitSatisfied = pinState->cv.wait_for(lock, std::chrono::seconds(5), [&] {
            return pinState->pinEntered || pinState->cancelFinished;
        });
        pinEntered = pinState->pinEntered;
    }
    Internal::DocumentCollaborationServiceTestAccess::setPostLifecycleAdmissionHook(nullptr);

    releaseOwnerGate.runNow();
    const bool blockerReady = blockerFuture.wait_for(std::chrono::seconds(5))
        == std::future_status::ready;
    if (!blockerReady) {
        releasePinBeforeCancelJoin.runNow();
        terminateIsolatedChildOnTimeout(
            "cancelCommandPinsDocumentLifetimeAcrossClose: owner blocker failed to finish"
        );
    }
    blockerFuture.get();

    const auto idleDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while ((!lanePin->isIdle() || !commandHandle.status().terminal())
           && std::chrono::steady_clock::now() < idleDeadline) {
        std::this_thread::yield();
    }
    const bool laneIdle = lanePin->isIdle();

    bool deleteObservedWhilePinned = false;
    bool closeIrrevocable = false;
    bool closed = false;
    std::atomic<bool> deleteSignaled {false};

    if (pinWaitSatisfied && laneIdle && pinEntered) {
        fastsignals::scoped_connection deleteConn
            = App::GetApplication().signalDeleteDocument.connect([&](const Document& doc) {
                  if (doc.getName() == _documentName) {
                      deleteSignaled.store(true, std::memory_order_release);
                  }
              });
        Internal::DocumentCollaborationServiceTestAccess::setPostMarkClosingHook(closingHook);
        auto closeFuture = std::async(std::launch::async, [&] {
            return App::GetApplication().closeDocument(_documentName.c_str());
        });
        ScopeExit releasePinBeforeCloseJoin([pinState] {
            Internal::DocumentCollaborationServiceTestAccess::setPostMarkClosingHook(nullptr);
            {
                std::lock_guard lock(pinState->mutex);
                pinState->releasePin = true;
            }
            pinState->cv.notify_all();
        });

        {
            std::unique_lock lock(pinState->mutex);
            closeIrrevocable = pinState->cv.wait_for(lock, std::chrono::seconds(5), [&] {
                return pinState->closeIrrevocable;
            });
        }
        deleteObservedWhilePinned = deleteSignaled.load(std::memory_order_acquire);

        releasePinBeforeCloseJoin.runNow();

        const bool cancelReady = cancelFuture.wait_for(std::chrono::seconds(5))
            == std::future_status::ready;
        const bool closeReady = closeFuture.wait_for(std::chrono::seconds(5))
            == std::future_status::ready;
        if (!cancelReady || !closeReady) {
            terminateIsolatedChildOnTimeout(
                "cancelCommandPinsDocumentLifetimeAcrossClose timed out after releasing pin "
                "(cancelReady="
                + std::to_string(cancelReady) + ", closeReady=" + std::to_string(closeReady) + ")"
            );
        }
        static_cast<void>(cancelFuture.get());
        closed = closeFuture.get();
    }
    else {
        releasePinBeforeCancelJoin.runNow();
        if (cancelFuture.wait_for(std::chrono::seconds(5)) != std::future_status::ready) {
            terminateIsolatedChildOnTimeout(
                "cancelCommandPinsDocumentLifetimeAcrossClose: cancelFuture timed out on cleanup"
            );
        }
        static_cast<void>(cancelFuture.get());
    }
    restoreHooksAndState.runNow();

    bool ownerGateTimedOut = false;
    {
        std::lock_guard lock(ownerGate->mutex);
        ownerGateTimedOut = ownerGate->waitTimedOut;
    }
    bool pinHookTimedOut = false;
    {
        std::lock_guard lock(pinState->mutex);
        pinHookTimedOut = pinState->pinWaitTimedOut;
    }

    EXPECT_TRUE(pinWaitSatisfied);
    EXPECT_TRUE(laneIdle);
    EXPECT_FALSE(ownerGateTimedOut) << "ownerGate wait_for timed out before release";
    EXPECT_FALSE(pinHookTimedOut) << "pinHook wait_for timed out before release";
    EXPECT_TRUE(
        pinEntered
    ) << "DocumentExecutionLane::cancelCommand must acquire a collaboration LifecyclePin "
         "before calling _document.recomputeCoordinator().cancel()";
    if (pinWaitSatisfied && laneIdle && pinEntered) {
        EXPECT_TRUE(closeIrrevocable);
        EXPECT_FALSE(deleteObservedWhilePinned)
            << "closeDocument must wait for cancelCommand's LifecyclePin before deleting Document";
        EXPECT_TRUE(closed);
        EXPECT_TRUE(deleteSignaled.load(std::memory_order_acquire));
        if (closed) {
            _document = nullptr;
        }
    }
}

TEST_F(DocumentCollaborationServiceTest, recomputeHandleStatusRejectsAfterLifetimeGateSealed)
{
    RUN_OR_SKIP_IN_ISOLATED_SUBPROCESS(
        "recomputeHandleStatusRejectsAfterLifetimeGateSealed",
        "recomputeHandleStatusRejectsAfterLifetimeGateSealed",
        std::chrono::seconds(15)
    );

    DocumentRecomputeRequest request;
    request.coalescingKey = "recompute-handle-status-after-seal";
    const auto recomputeId = _document->recomputeCoordinator().submit(std::move(request));
    ASSERT_NE(recomputeId, 0U);
    RecomputeHandle handle(*_document, recomputeId);
    ASSERT_EQ(handle.status().state, DocumentRecomputeState::Completed);

    BoundedHookBarrier afterDrain(std::chrono::seconds(5));
    ScopeExit restoreHook([&] {
        Internal::DocumentCollaborationServiceTestAccess::setPostAccessDrainHook(nullptr);
        afterDrain.deactivate();
        afterDrain.release();
    });
    Internal::DocumentCollaborationServiceTestAccess::setPostAccessDrainHook(
        &BoundedHookBarrier::invoke
    );
    auto close = std::async(std::launch::async, [&] {
        return App::GetApplication().closeDocument(_documentName.c_str());
    });
    ScopeExit releaseBeforeJoin([&] {
        Internal::DocumentCollaborationServiceTestAccess::setPostAccessDrainHook(nullptr);
        afterDrain.release();
    });

    const bool drained = afterDrain.waitUntilEntered(std::chrono::seconds(5));

    auto statusFuture = std::async(std::launch::async, [&] { return handle.status(); });
    const bool statusReady = statusFuture.wait_for(std::chrono::seconds(5))
        == std::future_status::ready;

    releaseBeforeJoin.runNow();
    const bool closeReady = close.wait_for(std::chrono::seconds(5)) == std::future_status::ready;
    if (!statusReady || !closeReady) {
        terminateIsolatedChildOnTimeout(
            "recomputeHandleStatusRejectsAfterLifetimeGateSealed timed out waiting for worker "
            "(statusReady="
            + std::to_string(statusReady) + ", closeReady=" + std::to_string(closeReady) + ")"
        );
    }

    EXPECT_TRUE(drained);
    EXPECT_FALSE(afterDrain.timedOut()) << "post-access-drain hook timed out before release";
    const auto snapshot = statusFuture.get();
    EXPECT_EQ(snapshot.state, DocumentRecomputeState::Cancelled)
        << "RecomputeHandle::status must return closed snapshot once lifetime gate is sealed";
    EXPECT_EQ(snapshot.diagnostic, "recompute document is no longer live");
    const bool closed = close.get();
    EXPECT_TRUE(closed);
    if (closed) {
        _document = nullptr;
    }
}

TEST_F(DocumentCollaborationServiceTest, recomputeHandleCancelRejectsAfterLifetimeGateSealed)
{
    RUN_OR_SKIP_IN_ISOLATED_SUBPROCESS(
        "recomputeHandleCancelRejectsAfterLifetimeGateSealed",
        "recomputeHandleCancelRejectsAfterLifetimeGateSealed",
        std::chrono::seconds(15)
    );

    DocumentRecomputeFeatureRequest feature;
    feature.featureId = "Target";
    feature.operationId = "recompute-handle-cancel-after-seal";
    feature.intent = detachedIntent("AfterSeal");
    feature.provenance = "recompute-handle-cancel-after-seal";
    DocumentRecomputeRequest request;
    request.coalescingKey = "recompute-handle-cancel-after-seal";
    request.features.push_back(std::move(feature));
    const auto recomputeId = _document->recomputeCoordinator().submit(std::move(request));
    ASSERT_NE(recomputeId, 0U);
    RecomputeHandle handle(*_document, recomputeId);
    ASSERT_EQ(handle.status().state, DocumentRecomputeState::Running);

    BoundedHookBarrier afterDrain(std::chrono::seconds(5));
    ScopeExit restoreHook([&] {
        Internal::DocumentCollaborationServiceTestAccess::setPostAccessDrainHook(nullptr);
        afterDrain.deactivate();
        afterDrain.release();
    });
    Internal::DocumentCollaborationServiceTestAccess::setPostAccessDrainHook(
        &BoundedHookBarrier::invoke
    );
    auto close = std::async(std::launch::async, [&] {
        return App::GetApplication().closeDocument(_documentName.c_str());
    });
    ScopeExit releaseBeforeJoin([&] {
        Internal::DocumentCollaborationServiceTestAccess::setPostAccessDrainHook(nullptr);
        afterDrain.release();
    });

    const bool drained = afterDrain.waitUntilEntered(std::chrono::seconds(5));

    auto cancelFuture = std::async(std::launch::async, [&] { return handle.cancel("after-seal"); });
    const bool cancelReady = cancelFuture.wait_for(std::chrono::seconds(5))
        == std::future_status::ready;

    releaseBeforeJoin.runNow();
    const bool closeReady = close.wait_for(std::chrono::seconds(5)) == std::future_status::ready;
    if (!cancelReady || !closeReady) {
        terminateIsolatedChildOnTimeout(
            "recomputeHandleCancelRejectsAfterLifetimeGateSealed timed out waiting for worker "
            "(cancelReady="
            + std::to_string(cancelReady) + ", closeReady=" + std::to_string(closeReady) + ")"
        );
    }

    EXPECT_TRUE(drained);
    EXPECT_FALSE(afterDrain.timedOut()) << "post-access-drain hook timed out before release";
    EXPECT_FALSE(cancelFuture.get())
        << "RecomputeHandle::cancel must return false without touching Document once "
           "lifetime gate is sealed";
    const bool closed = close.get();
    EXPECT_TRUE(closed);
    if (closed) {
        _document = nullptr;
    }
}

TEST_F(DocumentCollaborationServiceTest, recomputeHandleWaitReturnsClosedSnapshotAfterLifetimeGateSealed)
{
    RUN_OR_SKIP_IN_ISOLATED_SUBPROCESS(
        "recomputeHandleWaitReturnsClosedSnapshotAfterLifetimeGateSealed",
        "recomputeHandleWaitReturnsClosedSnapshotAfterLifetimeGateSealed",
        std::chrono::seconds(15)
    );

    DocumentRecomputeRequest request;
    request.coalescingKey = "recompute-handle-wait-after-seal";
    const auto recomputeId = _document->recomputeCoordinator().submit(std::move(request));
    ASSERT_NE(recomputeId, 0U);
    RecomputeHandle handle(*_document, recomputeId);

    BoundedHookBarrier afterDrain(std::chrono::seconds(5));
    ScopeExit restoreHook([&] {
        Internal::DocumentCollaborationServiceTestAccess::setPostAccessDrainHook(nullptr);
        afterDrain.deactivate();
        afterDrain.release();
    });
    Internal::DocumentCollaborationServiceTestAccess::setPostAccessDrainHook(
        &BoundedHookBarrier::invoke
    );
    auto close = std::async(std::launch::async, [&] {
        return App::GetApplication().closeDocument(_documentName.c_str());
    });
    ScopeExit releaseBeforeJoin([&] {
        Internal::DocumentCollaborationServiceTestAccess::setPostAccessDrainHook(nullptr);
        afterDrain.release();
    });

    const bool drained = afterDrain.waitUntilEntered(std::chrono::seconds(5));

    struct WaitOutcome
    {
        bool threw {false};
        std::string error;
        DocumentRecomputeSnapshot snapshot;
    };
    auto waitFuture = std::async(std::launch::async, [&] {
        WaitOutcome outcome;
        try {
            outcome.snapshot = handle.wait(std::chrono::milliseconds(100));
        }
        catch (const Base::Exception& ex) {
            outcome.threw = true;
            outcome.error = ex.what();
        }
        catch (const std::exception& ex) {
            outcome.threw = true;
            outcome.error = ex.what();
        }
        catch (...) {
            outcome.threw = true;
            outcome.error = "unknown exception";
        }
        return outcome;
    });
    const bool waitReady = waitFuture.wait_for(std::chrono::seconds(5)) == std::future_status::ready;

    releaseBeforeJoin.runNow();
    const bool closeReady = close.wait_for(std::chrono::seconds(5)) == std::future_status::ready;
    if (!waitReady || !closeReady) {
        terminateIsolatedChildOnTimeout(
            "recomputeHandleWaitReturnsClosedSnapshotAfterLifetimeGateSealed timed out waiting "
            "for worker (waitReady="
            + std::to_string(waitReady) + ", closeReady=" + std::to_string(closeReady) + ")"
        );
    }

    EXPECT_TRUE(drained);
    EXPECT_FALSE(afterDrain.timedOut()) << "post-access-drain hook timed out before release";
    const auto outcome = waitFuture.get();
    EXPECT_FALSE(outcome.threw) << "unexpected exception: " << outcome.error;
    EXPECT_EQ(outcome.snapshot.state, DocumentRecomputeState::Cancelled);
    EXPECT_EQ(outcome.snapshot.diagnostic, "recompute document is no longer live");
    const bool closed = close.get();
    EXPECT_TRUE(closed);
    if (closed) {
        _document = nullptr;
    }
}

TEST_F(DocumentCollaborationServiceTest, concurrentLaneAndRecomputeHandleAccessesDuringCloseStress)
{
    RUN_OR_SKIP_IN_ISOLATED_SUBPROCESS(
        "concurrentLaneAndRecomputeHandleAccessesDuringCloseStress",
        "concurrentLaneAndRecomputeHandleAccessesDuringCloseStress",
        std::chrono::seconds(60)
    );

    constexpr int kIterations = 50;
    for (int iter = 0; iter < kIterations; ++iter) {
        const std::string docName = App::GetApplication().getUniqueDocumentName("l1cStressClose");
        auto* stressDoc = App::GetApplication().newDocument(docName.c_str(), "Stress");
        ASSERT_NE(stressDoc, nullptr);
        auto* lane = stressDoc->executionLane();
        ASSERT_NE(lane, nullptr);
        const auto lanePin = lane->shared_from_this();

        DocumentRecomputeRequest request;
        request.coalescingKey = "l1c-stress-direct";
        const auto recomputeId = stressDoc->recomputeCoordinator().submit(std::move(request));
        ASSERT_NE(recomputeId, 0U);
        RecomputeHandle handle(*stressDoc, recomputeId);

        auto docHandle = stressDoc->executionHandle();
        DocumentCommand cmd;
        cmd.kind = DocumentCommandKind::Recompute;
        cmd.document = docHandle.identity();
        cmd.recompute = DocumentCommandRecomputePayload {};
        cmd.recompute->coalescingKey = "l1c-stress-lane";
        const auto outcome = docHandle.trySubmit(std::move(cmd));
        ASSERT_EQ(outcome.result, DocumentCommandSubmitResult::Accepted);
        DocumentCommandHandle commandHandle(outcome.commandId, docHandle.identity());

        struct StartGate
        {
            std::mutex mutex;
            std::condition_variable cv;
            int ready {0};
            bool go {false};
        };
        auto gate = std::make_shared<StartGate>();
        const auto waitForGo = [gate] {
            std::unique_lock lock(gate->mutex);
            ++gate->ready;
            gate->cv.notify_all();
            return gate->cv.wait_for(lock, std::chrono::seconds(5), [&] { return gate->go; });
        };

        auto statusWorker = std::async(std::launch::async, [&] {
            if (!waitForGo()) {
                return false;
            }
            for (int i = 0; i < 10; ++i) {
                if (const auto snap = lanePin->recomputeStatus(recomputeId)) {
                    if (snap->id != recomputeId) {
                        return false;
                    }
                }
            }
            return true;
        });
        auto cancelWorker = std::async(std::launch::async, [&] {
            if (!waitForGo()) {
                return false;
            }
            for (int i = 0; i < 10; ++i) {
                static_cast<void>(commandHandle.cancel("stress-cancel"));
            }
            return true;
        });
        auto handleWorker = std::async(std::launch::async, [&] {
            if (!waitForGo()) {
                return std::string("start gate timeout");
            }
            try {
                const auto s = handle.status();
                if (s.id != recomputeId) {
                    return std::string("bad status id");
                }
                static_cast<void>(handle.cancel("stress-cancel"));
                const auto w = handle.wait(std::chrono::milliseconds(50));
                if (w.id != recomputeId) {
                    return std::string("bad wait id");
                }
            }
            catch (const Base::Exception& ex) {
                return std::string(ex.what());
            }
            catch (const std::exception& ex) {
                return std::string(ex.what());
            }
            catch (...) {
                return std::string("unknown exception");
            }
            return std::string {};
        });
        ScopeExit releaseStartGate([gate] {
            {
                std::lock_guard lock(gate->mutex);
                gate->go = true;
            }
            gate->cv.notify_all();
        });

        bool allReady = false;
        {
            std::unique_lock lock(gate->mutex);
            allReady = gate->cv.wait_for(lock, std::chrono::seconds(5), [&] {
                return gate->ready == 3;
            });
            gate->go = true;
        }
        gate->cv.notify_all();

        std::atomic<bool> stopClosing {false};
        auto closeWorker = std::async(std::launch::async, [&, docName] {
            bool closed = false;
            const auto closeDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
            while (!closed && !stopClosing.load(std::memory_order_acquire)
                   && std::chrono::steady_clock::now() < closeDeadline) {
                closed = App::GetApplication().closeDocument(docName.c_str());
                if (!closed) {
                    std::this_thread::yield();
                }
            }
            return closed;
        });

        const bool closeReady = closeWorker.wait_for(std::chrono::seconds(5))
            == std::future_status::ready;
        stopClosing.store(true, std::memory_order_release);
        const bool statusReady = statusWorker.wait_for(std::chrono::seconds(5))
            == std::future_status::ready;
        const bool cancelReady = cancelWorker.wait_for(std::chrono::seconds(5))
            == std::future_status::ready;
        const bool handleReady = handleWorker.wait_for(std::chrono::seconds(5))
            == std::future_status::ready;

        if (!closeReady || !statusReady || !cancelReady || !handleReady) {
            terminateIsolatedChildOnTimeout(
                "concurrentLaneAndRecomputeHandleAccessesDuringCloseStress iteration "
                + std::to_string(iter) + " timed out (closeReady=" + std::to_string(closeReady)
                + ", statusReady=" + std::to_string(statusReady) + ", cancelReady="
                + std::to_string(cancelReady) + ", handleReady=" + std::to_string(handleReady) + ")"
            );
        }

        const bool closed = closeWorker.get();
        EXPECT_TRUE(allReady) << "iteration " << iter;
        EXPECT_TRUE(closed) << "iteration " << iter;
        EXPECT_TRUE(statusWorker.get()) << "iteration " << iter;
        EXPECT_TRUE(cancelWorker.get()) << "iteration " << iter;
        const auto handleError = handleWorker.get();
        EXPECT_TRUE(handleError.empty()) << "iteration " << iter << ": " << handleError;
    }
}

TEST_F(DocumentCollaborationServiceTest, recomputeHandleWaitRejectsReentrantOwnerClose)
{
    RUN_OR_SKIP_IN_ISOLATED_SUBPROCESS(
        "recomputeHandleWaitRejectsReentrantOwnerClose",
        "recomputeHandleWaitRejectsReentrantOwnerClose",
        std::chrono::seconds(15)
    );

    // 1. Owner-thread control (headless): wait() runs inline on the lane owner thread,
    //    which already holds the outer LifecyclePin in accessOwners.
    {
        const std::string ownerDocName = App::GetApplication().getUniqueDocumentName(
            "reentrantWaitOwnerControl"
        );
        auto* ownerDoc = App::GetApplication().newDocument(ownerDocName.c_str(), "OwnerControl");
        ASSERT_NE(ownerDoc, nullptr);
        auto* ownerLane = ownerDoc->executionLane();
        ASSERT_NE(ownerLane, nullptr);

        DocumentRecomputeRequest request;
        request.coalescingKey = "reentrant-owner-close-control";
        const auto recomputeId = ownerDoc->recomputeCoordinator().submit(std::move(request));
        ASSERT_NE(recomputeId, 0U);
        RecomputeHandle handle(*ownerDoc, recomputeId);

        std::atomic<bool> observerEntered {false};
        std::atomic<bool> observerReturned {false};
        std::atomic<bool> reentrantCloseResult {true};
        fastsignals::scoped_connection recomputedConn = ownerDoc->signalRecomputed.connect(
            [&](const Document& doc, const std::vector<DocumentObject*>&) {
                if (doc.getName() != ownerDocName) {
                    return;
                }
                observerEntered.store(true, std::memory_order_release);
                const bool closed = App::GetApplication().closeDocument(ownerDocName.c_str());
                reentrantCloseResult.store(closed, std::memory_order_release);
                observerReturned.store(true, std::memory_order_release);
            }
        );

        auto ownerWaitFuture = ownerLane->postToOwner([&] {
            EXPECT_TRUE(ownerDoc->isCollaborationOwnerThread());
            return handle.wait(std::chrono::seconds(2));
        });
        if (ownerWaitFuture.wait_for(std::chrono::seconds(3)) != std::future_status::ready) {
            terminateIsolatedChildOnTimeout(
                "[recomputeHandleWaitRejectsReentrantOwnerClose] DEADLOCK in owner-thread control "
                "(observerEntered="
                + std::to_string(observerEntered.load(std::memory_order_acquire)) + ", observerReturned="
                + std::to_string(observerReturned.load(std::memory_order_acquire)) + ")"
            );
        }
        const auto ownerSnapshot = ownerWaitFuture.get();
        recomputedConn.disconnect();

        EXPECT_TRUE(observerEntered.load(std::memory_order_acquire));
        EXPECT_TRUE(observerReturned.load(std::memory_order_acquire));
        EXPECT_FALSE(reentrantCloseResult.load(std::memory_order_acquire))
            << "owner-thread control must refuse reentrant close inside signalRecomputed";
        EXPECT_EQ(ownerSnapshot.id, recomputeId);
        EXPECT_EQ(ownerSnapshot.state, DocumentRecomputeState::Completed);

        auto closeFuture = std::async(std::launch::async, [ownerDocName] {
            return App::GetApplication().closeDocument(ownerDocName.c_str());
        });
        if (closeFuture.wait_for(std::chrono::seconds(5)) != std::future_status::ready) {
            terminateIsolatedChildOnTimeout(
                "[recomputeHandleWaitRejectsReentrantOwnerClose] normal close timed out after "
                "owner-thread control"
            );
        }
        EXPECT_TRUE(closeFuture.get());
    }

    // 2. GUI refusal behavior preserved: reentrant close during GUI wait is refused and
    //    live-document DocumentWouldBlock inside a blocking invoke is preserved.
    {
        const std::string guiDocName = App::GetApplication().getUniqueDocumentName(
            "reentrantWaitGuiRefusal"
        );
        auto* guiDoc = App::GetApplication().newDocument(guiDocName.c_str(), "GuiRefusal");
        ASSERT_NE(guiDoc, nullptr);

        DocumentRecomputeRequest request;
        request.coalescingKey = "reentrant-owner-close-gui";
        const auto recomputeId = guiDoc->recomputeCoordinator().submit(std::move(request));
        ASSERT_NE(recomputeId, 0U);
        RecomputeHandle handle(*guiDoc, recomputeId);

        std::atomic<bool> observerEntered {false};
        std::atomic<bool> reentrantCloseResult {true};
        fastsignals::scoped_connection recomputedConn = guiDoc->signalRecomputed.connect(
            [&](const Document& doc, const std::vector<DocumentObject*>&) {
                if (doc.getName() != guiDocName) {
                    return;
                }
                observerEntered.store(true, std::memory_order_release);
                reentrantCloseResult.store(
                    App::GetApplication().closeDocument(guiDocName.c_str()),
                    std::memory_order_release
                );
            }
        );

        {
            ScopedGuiTestDispatcher guiDispatcher;
            ASSERT_TRUE(App::DocumentWouldBlock::isGuiThread());

            const auto guiSnapshot = handle.wait(std::chrono::seconds(2));
            EXPECT_FALSE(guiDispatcher.invokeTimedOut());
            EXPECT_TRUE(observerEntered.load(std::memory_order_acquire));
            EXPECT_FALSE(reentrantCloseResult.load(std::memory_order_acquire))
                << "GUI closeDocument must be refused during RecomputeHandle::wait()";
            EXPECT_EQ(guiSnapshot.id, recomputeId);
            EXPECT_EQ(guiSnapshot.state, DocumentRecomputeState::Completed);

            {
                MainThreadSignalConfig::BlockingInvokeScope blockingScope;
                EXPECT_THROW(
                    static_cast<void>(handle.wait(std::chrono::milliseconds(50))),
                    App::DocumentWouldBlock
                );
            }

            recomputedConn.disconnect();
            EXPECT_TRUE(App::GetApplication().closeDocument(guiDocName.c_str()));
        }
    }

    // 3. Off-owner headless regression: signalRecomputed runs synchronously on the lane
    //    owner thread while the calling thread blocks in dispatchToOwner().
    ASSERT_FALSE(MainThreadSignalConfig::hasHooks());
    DocumentRecomputeRequest request;
    request.coalescingKey = "recompute-handle-wait-reentrant-owner-close";
    const auto recomputeId = _document->recomputeCoordinator().submit(std::move(request));
    ASSERT_NE(recomputeId, 0U);
    RecomputeHandle handle(*_document, recomputeId);

    std::atomic<bool> observerEntered {false};
    std::atomic<bool> observerReturned {false};
    std::atomic<bool> reentrantCloseResult {true};
    fastsignals::scoped_connection recomputedConn = _document->signalRecomputed.connect(
        [&](const Document& doc, const std::vector<DocumentObject*>&) {
            if (doc.getName() != _documentName) {
                return;
            }
            observerEntered.store(true, std::memory_order_release);
            const bool closed = App::GetApplication().closeDocument(_documentName.c_str());
            reentrantCloseResult.store(closed, std::memory_order_release);
            observerReturned.store(true, std::memory_order_release);
        }
    );

    auto waitFuture = std::async(std::launch::async, [&] {
        EXPECT_FALSE(_document->isCollaborationOwnerThread());
        return handle.wait(std::chrono::seconds(2));
    });
    if (waitFuture.wait_for(std::chrono::seconds(3)) != std::future_status::ready) {
        terminateIsolatedChildOnTimeout(
            "[recomputeHandleWaitRejectsReentrantOwnerClose] DEADLOCK: off-owner "
            "RecomputeHandle::wait() timed out after 3000 ms (observerEntered="
            + std::to_string(observerEntered.load(std::memory_order_acquire)) + ", observerReturned="
            + std::to_string(observerReturned.load(std::memory_order_acquire)) + ")"
        );
    }
    const auto snapshot = waitFuture.get();
    recomputedConn.disconnect();

    EXPECT_TRUE(observerEntered.load(std::memory_order_acquire));
    EXPECT_TRUE(observerReturned.load(std::memory_order_acquire));
    EXPECT_FALSE(reentrantCloseResult.load(std::memory_order_acquire))
        << "reentrant signalRecomputed closeDocument must be refused during off-owner "
           "RecomputeHandle::wait()";
    EXPECT_EQ(snapshot.id, recomputeId);
    EXPECT_EQ(snapshot.state, DocumentRecomputeState::Completed);

    auto closeFuture = std::async(std::launch::async, [&] {
        return App::GetApplication().closeDocument(_documentName.c_str());
    });
    if (closeFuture.wait_for(std::chrono::seconds(5)) != std::future_status::ready) {
        terminateIsolatedChildOnTimeout(
            "[recomputeHandleWaitRejectsReentrantOwnerClose] normal closeDocument timed out "
            "after off-owner RecomputeHandle::wait()"
        );
    }
    const bool normalClosed = closeFuture.get();
    EXPECT_TRUE(
        normalClosed
    ) << "normal closeDocument must succeed after off-owner RecomputeHandle::wait() finishes";
    if (normalClosed) {
        _document = nullptr;
    }
}

namespace
{

void runHarnessHookTimeoutPhase(
    const std::chrono::milliseconds barrierTimeout,
    const std::chrono::milliseconds closeWaitTimeout
)
{
    const std::string docName = App::GetApplication().getUniqueDocumentName("harnessHookTimeout");
    auto* tempDoc = App::GetApplication().newDocument(docName.c_str(), "HookTimeout");
    ASSERT_NE(tempDoc, nullptr);

    ScopeExit verifyCleanupFinished([&] {
        // Verify the global post-access-drain hook was restored to nullptr by ScopeExit.
        BoundedHookBarrier sentinel(std::chrono::milliseconds(100));
        const std::string secondDocName = App::GetApplication().getUniqueDocumentName(
            "harnessHookRestored"
        );
        auto* secondDoc = App::GetApplication().newDocument(secondDocName.c_str(), "HookRestored");
        EXPECT_NE(secondDoc, nullptr);
        if (secondDoc != nullptr) {
            EXPECT_TRUE(
                closeDocumentBounded(secondDocName, std::chrono::seconds(5), "harnessHookRestored")
            );
        }
        EXPECT_FALSE(sentinel.entered())
            << "global post-access-drain hook must be restored after scope exit";
        if (!sentinel.entered()) {
            std::cerr << "[harness_probe] CLEANUP_HOOK_VERIFIED_RESTORED=1\n" << std::flush;
        }
        std::cerr << "[harness_probe] CLEANUP_FINISHED=1\n" << std::flush;
    });

    BoundedHookBarrier afterDrain(barrierTimeout);
    {
        // Outer guard ensures global hook is cleared and barrier released even if construction
        // of `close` throws before the inner guard is created.
        ScopeExit restoreHookOnEarlyExit([&] {
            Internal::DocumentCollaborationServiceTestAccess::setPostAccessDrainHook(nullptr);
            afterDrain.deactivate();
            afterDrain.release();
        });
        Internal::DocumentCollaborationServiceTestAccess::setPostAccessDrainHook(
            &BoundedHookBarrier::invoke
        );
        auto close = std::async(std::launch::async, [docName] {
            return App::GetApplication().closeDocument(docName.c_str());
        });
        // Inner guard (constructed AFTER `close`) runs BEFORE `close.~future()` on normal exit,
        // early return, fatal ASSERT failure, or exception so the worker is released before
        // future destruction.
        ScopeExit releaseGateBeforeFutureJoin([&] {
            Internal::DocumentCollaborationServiceTestAccess::setPostAccessDrainHook(nullptr);
            afterDrain.deactivate();
            afterDrain.release();
            std::cerr << "[harness_probe] CLEANUP_GATE_RELEASED=1 CLEANUP_HOOK_RESTORED=1\n"
                      << std::flush;
        });

        EXPECT_TRUE(afterDrain.waitUntilEntered(std::chrono::seconds(5)));
        const auto closeStatus = close.wait_for(tests::scaledTimeout(closeWaitTimeout));
        if (closeStatus != std::future_status::ready) {
            releaseGateBeforeFutureJoin.runNow();
            if (close.wait_for(std::chrono::seconds(5)) != std::future_status::ready) {
                terminateIsolatedChildOnTimeout(
                    "[harness_probe] close worker remained stuck after releasing controllable gate"
                );
            }
            EXPECT_TRUE(close.get());
            EXPECT_FALSE(afterDrain.timedOut())
                << "cleanup must actively release the gate instead of waiting for barrier expiry";
            ASSERT_EQ(closeStatus, std::future_status::ready)
                << "[harness_probe] CLOSE_WAIT_TIMED_OUT=1";
        }
        EXPECT_TRUE(close.get());
        EXPECT_TRUE(afterDrain.timedOut())
            << "unreleased BoundedHookBarrier must expire and report timedOut()";
    }
}

}  // namespace

TEST_F(DocumentCollaborationServiceTest, boundedTestHarnessTimeoutReportsFailureAndCleansUp)
{
    if (isIsolatedChildMode("harness_timeout_probe")) {
        std::cerr << "entered harness_timeout_probe\n" << std::flush;
        std::mutex mutex;
        std::condition_variable cv;
        std::unique_lock lock(mutex);
        cv.wait(lock, [] { return false; });
        return;
    }
    if (isIsolatedChildMode("harness_injected_close_timeout")) {
        runHarnessHookTimeoutPhase(std::chrono::seconds(30), std::chrono::milliseconds(100));
        return;
    }
    if (isIsolatedChildMode("harness_unsupported_skip_probe")) {
        std::string skipReason;
        const auto dispatch = dispatchIsolatedSubprocessWithRunner(
            "boundedTestHarnessTimeoutReportsFailureAndCleansUp",
            "harness_unsupported_skip_probe",
            std::chrono::seconds(5),
            false,
            [](const std::string&, const std::string&, const std::chrono::milliseconds) {
                IsolatedSubprocessResult unsupported;
                unsupported.supported = false;
                unsupported.startError
                    = "simulated unsupported platform: isolated subprocess unavailable";
                return unsupported;
            },
            &skipReason
        );
        if (dispatch == IsolatedDispatchOutcome::UnsupportedPlatform) {
            GTEST_SKIP() << skipReason;
        }
        std::cerr << "UNEXPECTED_BODY_ENTRY=1\n" << std::flush;
        FAIL() << "unsupported isolation branch must GTEST_SKIP before entering test body";
    }

    // Wrap the entire probe (hook-expiry, injected-failure, uninterruptible-timeout,
    // unsupported-skip verification, and health checks) inside parent subprocess isolation,
    // explicitly GTEST_SKIPping on platforms without safe isolation support.
    RUN_OR_SKIP_IN_ISOLATED_SUBPROCESS(
        "boundedTestHarnessTimeoutReportsFailureAndCleansUp",
        "boundedTestHarnessTimeoutReportsFailureAndCleansUp",
        // More than the limits of the three children below together.
        std::chrono::seconds(120)
    );

    // 1. BoundedHookBarrier timeout path: an unreleased hook wait expires within its bound,
    //    sets timedOut() for explicit failure reporting, allows close to join cleanly, and
    //    ScopeExit restores the global hook before destroying state.
    runHarnessHookTimeoutPhase(std::chrono::milliseconds(100), std::chrono::seconds(5));

    // 2. Injected close-timeout / fatal-assertion cleanup regression: close is still parked in
    //    afterDrain when close.wait_for expires. Cleanup must release the controllable gate and
    //    restore the global hook before joining close, reporting explicit failure within the
    //    parent deadline.
    {
        const auto injected = runIsolatedSubprocess(
            "DocumentCollaborationServiceTest.boundedTestHarnessTimeoutReportsFailureAndCleansUp",
            "harness_injected_close_timeout",
            // Long enough to start the child on a loaded machine, and shorter than the 30 s
            // the hook holds close when the cleanup does not release it.
            std::chrono::seconds(10)
        );
        ASSERT_TRUE(injected.supported);
        ASSERT_TRUE(injected.started) << injected.startError;
        EXPECT_FALSE(injected.timedOut)
            << "injected close-timeout assertion hung during cleanup instead of releasing "
               "gate before future destruction; output:\n"
            << injected.output;
        EXPECT_TRUE(injected.exitedNormally)
            << "injected close-timeout child terminated abnormally (signal " << injected.termSignal
            << "); output:\n"
            << injected.output;
        if (injected.exitedNormally) {
            EXPECT_EQ(injected.exitCode, 1)
                << "injected close-timeout child must exit with explicit gtest failure; "
                   "output:\n"
                << injected.output;
        }
        EXPECT_NE(injected.output.find("CLOSE_WAIT_TIMED_OUT=1"), std::string::npos)
            << "injected close-timeout child must report explicit close-wait failure; output:\n"
            << injected.output;
        EXPECT_NE(injected.output.find("CLEANUP_GATE_RELEASED=1"), std::string::npos)
            << "injected close-timeout child must release controllable gate during cleanup; "
               "output:\n"
            << injected.output;
        EXPECT_NE(injected.output.find("CLEANUP_HOOK_RESTORED=1"), std::string::npos)
            << "injected close-timeout child must restore global hook during cleanup; output:\n"
            << injected.output;
        EXPECT_NE(injected.output.find("CLEANUP_HOOK_VERIFIED_RESTORED=1"), std::string::npos)
            << "injected close-timeout child must verify hook restoration after cleanup; "
               "output:\n"
            << injected.output;
        EXPECT_NE(injected.output.find("CLEANUP_FINISHED=1"), std::string::npos)
            << "injected close-timeout child must finish cleanup before exiting; output:\n"
            << injected.output;
    }

    // 3. Isolated subprocess timeout path: a genuinely uninterruptible wait in the child is
    //    bounded, terminated, and reaped by the parent without leaving blocked threads alive.
    {
        const auto result = runIsolatedSubprocess(
            "DocumentCollaborationServiceTest.boundedTestHarnessTimeoutReportsFailureAndCleansUp",
            "harness_timeout_probe",
            std::chrono::seconds(2),
            "entered harness_timeout_probe"
        );
        ASSERT_TRUE(result.supported);
        ASSERT_TRUE(result.started) << result.startError;
        EXPECT_TRUE(result.timedOut)
            << "isolated timeout probe must report timedOut=true; output:\n"
            << result.output;
        EXPECT_NE(result.output.find("entered harness_timeout_probe"), std::string::npos)
            << "isolated child must have entered the blocked state before timeout; output:\n"
            << result.output;

        const std::string postProbeDocName = App::GetApplication().getUniqueDocumentName(
            "harnessPostProbeHealthy"
        );
        auto* postProbeDoc = App::GetApplication().newDocument(postProbeDocName.c_str(), "PostProbe");
        ASSERT_NE(postProbeDoc, nullptr);
        EXPECT_TRUE(
            closeDocumentBounded(postProbeDocName, std::chrono::seconds(5), "harnessPostProbeHealthy")
        );
    }

    // 4. Unsupported-platform branch verification: when runIsolatedSubprocess reports
    //    supported=false, dispatch returns UnsupportedPlatform and the test explicitly
    //    GTEST_SKIPs before entering the risky test body.
    {
        const auto skipped = runIsolatedSubprocess(
            "DocumentCollaborationServiceTest.boundedTestHarnessTimeoutReportsFailureAndCleansUp",
            "harness_unsupported_skip_probe",
            std::chrono::seconds(10)
        );
        ASSERT_TRUE(skipped.supported);
        ASSERT_TRUE(skipped.started) << skipped.startError;
        EXPECT_FALSE(skipped.timedOut) << skipped.output;
        EXPECT_TRUE(skipped.exitedNormally) << skipped.output;
        if (skipped.exitedNormally) {
            EXPECT_EQ(skipped.exitCode, 0) << skipped.output;
        }
        EXPECT_NE(skipped.output.find("SKIPPED"), std::string::npos)
            << "unsupported platform branch must emit GTEST_SKIP; output:\n"
            << skipped.output;
        EXPECT_NE(
            skipped.output.find("simulated unsupported platform: isolated subprocess unavailable"),
            std::string::npos
        ) << "unsupported platform branch must report skip reason; output:\n"
          << skipped.output;
        EXPECT_EQ(skipped.output.find("UNEXPECTED_BODY_ENTRY=1"), std::string::npos)
            << "unsupported platform branch must never enter the risky test body; output:\n"
            << skipped.output;
    }
}

namespace
{

std::mutex ownerSetterWaitMutex;
std::condition_variable ownerSetterWaitCv;
std::atomic<bool> ownerSetterWaitObserved {false};
std::atomic<std::thread::id> ownerSetterWaitThread {};

void recordOwnerSetterWait()
{
    if (std::this_thread::get_id() != ownerSetterWaitThread.load(std::memory_order_acquire)) {
        return;
    }
    {
        std::lock_guard lock(ownerSetterWaitMutex);
        ownerSetterWaitObserved.store(true, std::memory_order_release);
    }
    ownerSetterWaitCv.notify_all();
}

class OwnerSetterWaitProbe final
{
public:
    explicit OwnerSetterWaitProbe(std::thread::id expectedThread)
    {
        ownerSetterWaitObserved.store(false, std::memory_order_release);
        ownerSetterWaitThread.store(expectedThread, std::memory_order_release);
        Internal::setAdmissionBlockedHookForTesting(&recordOwnerSetterWait);
    }

    ~OwnerSetterWaitProbe()
    {
        Internal::setAdmissionBlockedHookForTesting(nullptr);
        ownerSetterWaitThread.store(std::thread::id {}, std::memory_order_release);
    }

    OwnerSetterWaitProbe(const OwnerSetterWaitProbe&) = delete;
    OwnerSetterWaitProbe& operator=(const OwnerSetterWaitProbe&) = delete;

    [[nodiscard]] bool wait() const
    {
        std::unique_lock lock(ownerSetterWaitMutex);
        return ownerSetterWaitCv.wait_for(
            lock,
            tests::scaledTimeout(std::chrono::seconds(5)),
            [] { return ownerSetterWaitObserved.load(std::memory_order_acquire); });
    }
};

}  // namespace

TEST_F(DocumentCollaborationServiceTest,
       workerSetterObserverRecomputeCompletesWithConcurrentCommit)
{
    RUN_OR_SKIP_IN_ISOLATED_SUBPROCESS(
        "workerSetterObserverRecomputeCompletesWithConcurrentCommit",
        "workerSetterObserverRecomputeCompletesWithConcurrentCommit",
        std::chrono::seconds(15)
    );
    auto* lane = _document->executionLane();
    ASSERT_NE(lane, nullptr);
    auto* target = static_cast<FeatureTest*>(_target);
    ASSERT_NE(target, nullptr);
    target->Integer.setValue(10);
    _document->recompute();
    target->enforceRecompute();
    const long executionsBefore = target->ExecCount.getValue();
    const auto identity = _document->collaborationObjectIdentity(*target);
    ASSERT_FALSE(identity.empty());

    std::promise<void> setterEntered;
    auto setterEnteredFuture = setterEntered.get_future();
    std::promise<void> startRecompute;
    auto startRecomputeFuture = startRecompute.get_future();
    std::atomic<bool> observerRan {false};
    auto connection = target->signalBeforeChange.connect(
        [&](const DocumentObject& object, const Property& property) {
            if (&object != target || &property != &target->Label) {
                return;
            }
            observerRan.store(true, std::memory_order_release);
            setterEntered.set_value();
            startRecomputeFuture.wait();
            _document->recompute();
        });

    auto worker = std::async(std::launch::async, [&] { target->Label.setValue("Setter"); });
    if (setterEnteredFuture.wait_for(tests::scaledTimeout(std::chrono::seconds(5)))
        != std::future_status::ready) {
        terminateIsolatedChildOnTimeout("setter observer did not enter");
    }

    OwnerSetterWaitProbe commitWaitsForSetter(lane->ownerThreadId());
    std::atomic<int> commitCalls {0};
    auto committer = std::async(std::launch::async, [&] {
        CollaborationCompatibilityMutation mutation;
        mutation.scope = CollaborationCompatibilityScope::ObjectModel;
        mutation.objectName = "Target";
        mutation.stableObjectIdentity = identity;
        mutation.propertyName = "Integer";
        return _document->collaborationService().commitCompatibilityMutationWithPolicy(
            std::move(mutation),
            [&] {
                target->Integer.setValue(20);
                commitCalls.fetch_add(1, std::memory_order_acq_rel);
            },
            CollaborationCompatibilityRecomputePolicy::Deferred);
    });

    if (!commitWaitsForSetter.wait()) {
        terminateIsolatedChildOnTimeout("concurrent commit did not wait for the active setter");
    }
    startRecompute.set_value();

    const auto timeout = tests::scaledTimeout(std::chrono::seconds(5));
    if (worker.wait_for(timeout) != std::future_status::ready) {
        terminateIsolatedChildOnTimeout("setter observer recompute deadlocked");
    }
    if (committer.wait_for(timeout) != std::future_status::ready) {
        terminateIsolatedChildOnTimeout("concurrent commit deadlocked behind setter recompute");
    }
    worker.get();
    const auto commitResult = committer.get();
    connection.disconnect();

    EXPECT_TRUE(observerRan.load(std::memory_order_acquire));
    EXPECT_EQ(commitResult.status, DocumentCommitStatus::Committed) << commitResult.message;
    EXPECT_EQ(commitCalls.load(std::memory_order_acquire), 1);
    EXPECT_STREQ(target->Label.getValue(), "Setter");
    EXPECT_EQ(target->Integer.getValue(), 20);
    EXPECT_EQ(target->ExecCount.getValue(), executionsBefore + 1);
    EXPECT_FALSE(atomicPresentationMutationAdmissionActive());
}

TEST_F(DocumentCollaborationServiceTest, workerSetterObserverCommitIsRefused)
{
    RUN_OR_SKIP_IN_ISOLATED_SUBPROCESS(
        "workerSetterObserverCommitIsRefused",
        "workerSetterObserverCommitIsRefused",
        std::chrono::seconds(15)
    );
    ASSERT_NE(_document->executionLane(), nullptr);
    auto prepared = prepare("setter-observer-commit", "Committed");
    std::atomic<bool> observed {false};
    DocumentCommitStatus status = DocumentCommitStatus::Busy;
    auto connection = _target->signalBeforeChange.connect(
        [&](const DocumentObject&, const Property& property) {
            if (&property == &_target->Label) {
                observed.store(true);
                status = _document->collaborationService()
                             .commitEdit(_session.sessionId(), prepared).status;
            }
        });
    auto worker = std::async(std::launch::async, [&] { _target->Label.setValue("Setter"); });
    if (worker.wait_for(tests::scaledTimeout(std::chrono::seconds(5)))
        != std::future_status::ready) {
        terminateIsolatedChildOnTimeout("setter observer commit deadlocked");
    }
    worker.get();
    EXPECT_TRUE(observed.load());
    EXPECT_EQ(status, DocumentCommitStatus::Busy);
    EXPECT_STREQ(_target->Label.getValue(), "Setter");
    connection.disconnect();
    auto retry = prepare("setter-observer-retry", "Committed");
    const auto result = _document->collaborationService().commitEdit(_session.sessionId(), retry);
    EXPECT_EQ(result.status, DocumentCommitStatus::Committed);
}

TEST_F(DocumentCollaborationServiceTest, workerSetterObserverCompatibilityCommitIsRefused)
{
    RUN_OR_SKIP_IN_ISOLATED_SUBPROCESS(
        "workerSetterObserverCompatibilityCommitIsRefused",
        "workerSetterObserverCompatibilityCommitIsRefused",
        std::chrono::seconds(15)
    );
    ASSERT_NE(_document->executionLane(), nullptr);
    std::atomic<bool> observed {false};
    std::atomic<int> calls {0};
    DocumentCommitStatus status = DocumentCommitStatus::Committed;
    auto connection = _target->signalBeforeChange.connect(
        [&](const DocumentObject&, const Property& property) {
            if (&property == &_target->Label) {
                observed.store(true);
                status = _document->collaborationService()
                             .commitCompatibilityMutation({}, [&] { ++calls; }).status;
            }
        });
    auto worker = std::async(std::launch::async, [&] { _target->Label.setValue("Setter"); });
    if (worker.wait_for(tests::scaledTimeout(std::chrono::seconds(5)))
        != std::future_status::ready) {
        terminateIsolatedChildOnTimeout("setter observer compatibility commit deadlocked");
    }
    worker.get();
    EXPECT_TRUE(observed.load());
    EXPECT_EQ(status, DocumentCommitStatus::Busy);
    EXPECT_EQ(calls.load(), 0);
    EXPECT_STREQ(_target->Label.getValue(), "Setter");
    connection.disconnect();
    const auto result = _document->collaborationService().commitCompatibilityMutation(
        {}, [&] { ++calls; });
    EXPECT_EQ(result.status, DocumentCommitStatus::Committed);
    EXPECT_EQ(calls.load(), 1);
}

TEST_F(DocumentCollaborationServiceTest, workerSetterObserverRecomputeCommitIsRefused)
{
    RUN_OR_SKIP_IN_ISOLATED_SUBPROCESS(
        "workerSetterObserverRecomputeCommitIsRefused",
        "workerSetterObserverRecomputeCommitIsRefused",
        std::chrono::seconds(15)
    );
    ASSERT_NE(_document->executionLane(), nullptr);
    auto prepared = prepare("setter-observer-recompute", "Committed");
    std::atomic<bool> observed {false};
    DocumentCommitStatus status = DocumentCommitStatus::Committed;
    auto connection = _target->signalBeforeChange.connect(
        [&](const DocumentObject&, const Property& property) {
            if (&property == &_target->Label) {
                observed.store(true);
                status = Internal::DocumentCollaborationServiceTestAccess::commitRecompute(
                    _document->collaborationService(), _session.sessionId(), prepared).status;
            }
        });
    auto worker = std::async(std::launch::async, [&] { _target->Label.setValue("Setter"); });
    if (worker.wait_for(tests::scaledTimeout(std::chrono::seconds(5)))
        != std::future_status::ready) {
        terminateIsolatedChildOnTimeout("setter observer recompute commit deadlocked");
    }
    worker.get();
    EXPECT_TRUE(observed.load());
    EXPECT_EQ(status, DocumentCommitStatus::Busy);
    EXPECT_STREQ(_target->Label.getValue(), "Setter");
    connection.disconnect();
    auto retry = prepare("setter-observer-recompute-retry", "Committed");
    const auto result = Internal::DocumentCollaborationServiceTestAccess::commitRecompute(
        _document->collaborationService(), _session.sessionId(), retry);
    EXPECT_EQ(result.status, DocumentCommitStatus::Committed) << result.message;
}

#undef RUN_OR_SKIP_IN_ISOLATED_SUBPROCESS

TEST_F(DocumentCollaborationServiceTest, pythonFacadeReturnsOpaquePreparedHandleAndStructuredResults)
{
    Base::PyGILStateLocker gil;
    PyObject* pythonDocument = _document->getPyObject();
    ASSERT_NE(pythonDocument, nullptr);

    PyObject* session =
        PyObject_CallMethod(pythonDocument, "beginEditSession", "s", "python-actor");
    ASSERT_NE(session, nullptr);
    PyObject* sessionIdObject = PyDict_GetItemString(session, "session_id");
    ASSERT_NE(sessionIdObject, nullptr);
    const char* sessionIdText = PyUnicode_AsUTF8(sessionIdObject);
    ASSERT_NE(sessionIdText, nullptr);
    const std::string sessionId(sessionIdText);

    PyObject* revisionKeys = Py_BuildValue("[{s:s,s:s}]",
                                           "kind",
                                           "ObjectModel",
                                           "subject",
                                           "Target");
    ASSERT_NE(revisionKeys, nullptr);
    PyObject* snapshot = PyObject_CallMethod(pythonDocument,
                                             "snapshotForEdit",
                                             "sO",
                                             sessionId.c_str(),
                                             revisionKeys);
    ASSERT_NE(snapshot, nullptr);
    PyObject* revisions = PyDict_GetItemString(snapshot, "revisions");
    ASSERT_NE(revisions, nullptr);
    EXPECT_EQ(PyList_Size(revisions), 1);

    PyObject* arguments = Py_BuildValue("{s:s,s:s,s:s}",
                                        "object",
                                        "Target",
                                        "value",
                                        "From Python",
                                        "mode",
                                        "");
    ASSERT_NE(arguments, nullptr);
    PyObject* prepared = PyObject_CallMethod(pythonDocument,
                                             "prepareEdit",
                                             "sssOs",
                                             sessionId.c_str(),
                                             "python-label",
                                             TestOperationType.data(),
                                             arguments,
                                             "python-test");
    ASSERT_NE(prepared, nullptr);
    EXPECT_TRUE(PyCapsule_IsValid(prepared, "App.PreparedEdit"));

    PyObject* commit = PyObject_CallMethod(pythonDocument,
                                           "commitEdit",
                                           "sO",
                                           sessionId.c_str(),
                                           prepared);
    ASSERT_NE(commit, nullptr);
    PyObject* status = PyDict_GetItemString(commit, "status");
    ASSERT_NE(status, nullptr);
    EXPECT_STREQ(PyUnicode_AsUTF8(status), "Committed");
    EXPECT_EQ(_target->Label.getStrValue(), "From Python");
    EXPECT_NE(PyDict_GetItemString(commit, "published_revisions"), nullptr);

    PyObject* cancelled = PyObject_CallMethod(pythonDocument,
                                              "cancelEdit",
                                              "ss",
                                              sessionId.c_str(),
                                              "binding test done");
    ASSERT_NE(cancelled, nullptr);
    EXPECT_EQ(PyObject_IsTrue(cancelled), 1);
    PyObject* finalStatus = PyObject_CallMethod(pythonDocument,
                                                "editSessionStatus",
                                                "s",
                                                sessionId.c_str());
    ASSERT_NE(finalStatus, nullptr);
    EXPECT_STREQ(PyUnicode_AsUTF8(PyDict_GetItemString(finalStatus, "status")),
                 "Cancelled");

    Py_DECREF(finalStatus);
    Py_DECREF(cancelled);
    Py_DECREF(commit);
    Py_DECREF(prepared);
    Py_DECREF(arguments);
    Py_DECREF(snapshot);
    Py_DECREF(revisionKeys);
    Py_DECREF(session);
    Py_DECREF(pythonDocument);
}

TEST_F(DocumentCollaborationServiceTest, commitsBehindRevisionAndObserverBoundary)
{
    auto prepared = prepare("set-label", "After");
    const auto undosBefore = _document->getAvailableUndos();
    const auto modelKey = DocumentRevisionKey::objectModel("Target");
    const auto before = _document->collaborationRevisions().current(modelKey);
    bool observerRan = false;
    auto connection = _document->signalCommitTransaction.connect([&](const Document&) {
        observerRan = true;
        EXPECT_EQ(_target->Label.getStrValue(), "After");
        EXPECT_EQ(_document->collaborationRevisions().current(modelKey), before + 1);
    });

    const auto result =
        _document->collaborationService().commitEdit(_session.sessionId(), prepared);
    EXPECT_TRUE(result.committed());
    EXPECT_TRUE(observerRan);
    EXPECT_EQ(_target->Label.getStrValue(), "After");
    EXPECT_EQ(_document->collaborationRevisions().current(modelKey), before + 1);
    EXPECT_EQ(_document->getAvailableUndos(), undosBefore + 1)
        << "the coordinator mutation and its derived recompute share one user undo entry";
}

TEST_F(DocumentCollaborationServiceTest,
       eagerRecomputeClosesOverAGroupReachedOnlyThroughAnUnrelatedOutListMember)
{
    // Owner is a dependent-only group: the eager plan's old seed -- the
    // touched object plus one hop of getInListRecursive() -- never reaches
    // it. _target links straight to Leaf; Leaf's only other link is Owner's
    // Group membership, which sits entirely outside that seed.
    auto* leaf = _document->addObject<FeatureTest>("Leaf");
    auto* owner = _document->addObject<DocumentObjectGroup>("Owner");
    ASSERT_NE(leaf, nullptr);
    ASSERT_NE(owner, nullptr);
    EXPECT_FALSE(owner->addObject(leaf).empty());  // Owner --Group--> Leaf
    static_cast<FeatureTest*>(_target)->Source1.setValue(leaf);  // Target --Source1--> Leaf
    _document->recompute();
    ASSERT_FALSE(_document->mustExecute());

    // An ordinary eager compatibility edit that only relabels Target: the
    // plan seeds {Target}, and Target's dependency closure force-executed
    // under it is {Leaf, Target}. Settling Leaf enforces recompute on its
    // in-list, which includes Owner -- outside that plan before the fix, so
    // the authoritative recompute leaves it Touched and the commit is
    // rejected even though the recompute itself reported no error.
    auto prepared = prepare("relabel-with-cross-branch-owner", "After");

    const auto result =
        _document->collaborationService().commitEdit(_session.sessionId(), prepared);

    EXPECT_TRUE(result.committed()) << result.message;
    EXPECT_EQ(_target->Label.getStrValue(), "After");
    EXPECT_FALSE(_document->mustExecute());
    EXPECT_FALSE(owner->isTouched());
}

TEST_F(DocumentCollaborationServiceTest,
       emptyCoordinatorPublicationCommitsWithoutAdvancingRevisionJournal)
{
    const auto identity = _document->collaborationIdentity();
    DocumentRevisionCursor cursor {identity.instanceId, identity.lifecycleEpoch, 0};
    const auto sequenceBefore =
        _document->collaborationRevisions().pollPublications(cursor, 0).latestSequence;
    const auto undosBefore = _document->getAvailableUndos();
    auto prepared = prepare("empty-publication", "unused", "empty-publication");

    const auto result =
        _document->collaborationService().commitEdit(_session.sessionId(), prepared);

    EXPECT_TRUE(result.committed()) << result.message;
    EXPECT_TRUE(result.publishedRevisions.empty());
    EXPECT_EQ(_target->Label.getStrValue(), "Before");
    EXPECT_EQ(_document->collaborationRevisions()
                  .pollPublications(cursor, 0)
                  .latestSequence,
              sequenceBefore);
    // Successful admission without a change must not create an undo step.
    EXPECT_EQ(_document->getAvailableUndos(), undosBefore);
    EXPECT_TRUE(_document->getMutationReadiness().ready);
}

TEST_F(DocumentCollaborationServiceTest,
       postReservationFailureReleasesRevisionLockBeforeStableObserver)
{
    auto prepared = prepare("post-reservation-failure", "After");
    const auto modelKey = DocumentRevisionKey::objectModel("Target");
    const auto revisionBefore =
        _document->collaborationRevisions().current(modelKey);
    int stableCalls = 0;
    auto stableConnection = _document->signalBecameStable.connect(
        [&](const Document&) {
            ++stableCalls;
            EXPECT_EQ(_document->collaborationRevisions().current(modelKey),
                      revisionBefore);
            EXPECT_EQ(_target->Label.getStrValue(), "Before");
            EXPECT_TRUE(_document->getMutationReadiness().ready);
        });
    Internal::DocumentCommitCoordinatorTestAccess::setPostReservationHook(+[] {
        throw std::runtime_error("injected post-reservation failure");
    });

    const auto result =
        _document->collaborationService().commitEdit(_session.sessionId(), prepared);
    Internal::DocumentCommitCoordinatorTestAccess::setPostReservationHook(nullptr);

    EXPECT_EQ(result.status, DocumentCommitStatus::PublicationFailed);
    EXPECT_NE(result.message.find("injected post-reservation failure"),
              std::string::npos);
    EXPECT_EQ(stableCalls, 1);
    EXPECT_EQ(_document->collaborationRevisions().current(modelKey), revisionBefore);
    EXPECT_EQ(_target->Label.getStrValue(), "Before");
    EXPECT_FALSE(_document->hasPendingTransaction());
}

TEST_F(DocumentCollaborationServiceTest, observerFailureCannotSplitCommitAndPublication)
{
    auto prepared = prepare("throwing-observer", "After");
    const auto modelKey = DocumentRevisionKey::objectModel("Target");
    const auto before = _document->collaborationRevisions().current(modelKey);
    auto connection = _document->signalCommitTransaction.connect([](const Document&) {
        throw std::runtime_error("injected observer failure");
    });

    const auto result =
        _document->collaborationService().commitEdit(_session.sessionId(), prepared);
    EXPECT_TRUE(result.committed());
    EXPECT_EQ(_target->Label.getStrValue(), "After");
    EXPECT_EQ(_document->collaborationRevisions().current(modelKey), before + 1);
}

TEST_F(DocumentCollaborationServiceTest, applyFailureRestoresValueWithoutPublication)
{
    auto prepared = prepare("apply-failure", "Transient", "apply-failure");
    const auto modelKey = DocumentRevisionKey::objectModel("Target");
    const auto before = _document->collaborationRevisions().current(modelKey);

    const auto result =
        _document->collaborationService().commitEdit(_session.sessionId(), prepared);
    EXPECT_EQ(result.status, DocumentCommitStatus::ApplyFailed);
    EXPECT_EQ(_target->Label.getStrValue(), "Before");
    EXPECT_EQ(_document->collaborationRevisions().current(modelKey), before);
}

TEST_F(DocumentCollaborationServiceTest, preparedOperationCannotEscapeCoordinatorTransaction)
{
    const std::vector<std::string> modes {
        "transaction-open",
        "transaction-active",
        "transaction-rename",
        "transaction-commit",
        "transaction-abort",
        "transaction-undo",
        "transaction-redo",
        "transaction-clear-undos",
        "transaction-lock",
        "transaction-unlock",
        "transaction-undo-limit",
        "transaction-stack-limit",
        "transaction-mode",
    };
    const auto modelKey = DocumentRevisionKey::objectModel("Target");
    const auto revisionBefore = _document->collaborationRevisions().current(modelKey);

    for (const auto& mode : modes) {
        auto escaped = prepare("escape-" + mode, "Transient", mode);
        const auto result =
            _document->collaborationService().commitEdit(_session.sessionId(), escaped);
        EXPECT_EQ(result.status, DocumentCommitStatus::ApplyFailed) << mode;
        EXPECT_EQ(_target->Label.getStrValue(), "Before") << mode;
        EXPECT_EQ(_document->collaborationRevisions().current(modelKey), revisionBefore) << mode;
        EXPECT_TRUE(result.publishedRevisions.empty()) << mode;
        EXPECT_FALSE(_document->hasPendingTransaction()) << mode;
        EXPECT_FALSE(_document->isTransactionLocked()) << mode;
    }

    auto valid = prepare("after-transaction-escape-attempts", "After");
    const auto validResult =
        _document->collaborationService().commitEdit(_session.sessionId(), valid);
    EXPECT_TRUE(validResult.committed());
    EXPECT_EQ(_target->Label.getStrValue(), "After");
    EXPECT_EQ(_document->collaborationRevisions().current(modelKey), revisionBefore + 1);
}

TEST_F(DocumentCollaborationServiceTest, stableReadAdmissionClosesDuringPreparedCommit)
{
    const auto modelKey = DocumentRevisionKey::objectModel("Target");
    const auto revisionBefore = _document->collaborationRevisions().current(modelKey);

    for (const auto& mode : {"reentrant-snapshot", "reentrant-prepare"}) {
        auto reentrant = prepare("blocked-" + std::string(mode), "Transient", mode);
        const auto result =
            _document->collaborationService().commitEdit(_session.sessionId(), reentrant);
        EXPECT_EQ(result.status, DocumentCommitStatus::ApplyFailed) << mode;
        EXPECT_EQ(_target->Label.getStrValue(), "Before") << mode;
        EXPECT_EQ(_document->collaborationRevisions().current(modelKey), revisionBefore) << mode;
        EXPECT_TRUE(result.publishedRevisions.empty()) << mode;
    }
}

TEST_F(DocumentCollaborationServiceTest, stableReadAdmissionRequiresCleanNativeState)
{
    _target->touch();
    EXPECT_THROW(static_cast<void>(_document->collaborationService().snapshotForEdit(
                     _session.sessionId(), {DocumentRevisionKey::objectModel("Target")})),
                 Base::RuntimeError);
    const auto modelKey = DocumentRevisionKey::objectModel("Target");
    const auto modelRevisionBefore =
        _document->collaborationRevisions().current(modelKey);
    auto dirtyPrepared = _document->collaborationService().prepareEdit(
        _session.sessionId(),
        "dirty-preparation",
        intent("Must Not Apply"),
        "native-test");
    const auto dirtyResult = _document->collaborationService().commitEdit(
        _session.sessionId(), dirtyPrepared);
    EXPECT_EQ(dirtyResult.status, DocumentCommitStatus::Busy) << dirtyResult.message;
    EXPECT_NE(dirtyResult.message.find(
                  "pending recompute work outside the prepared operation"),
              std::string::npos)
        << dirtyResult.message;
    EXPECT_EQ(_target->Label.getStrValue(), "Before");
    EXPECT_EQ(_document->collaborationRevisions().current(modelKey),
              modelRevisionBefore);
    EXPECT_TRUE(dirtyResult.publishedRevisions.empty());

    _document->recompute();
    ASSERT_NE(_document->openTransaction("ordinary native transaction"), 0);
    EXPECT_THROW(static_cast<void>(_document->collaborationService().snapshotForEdit(
                     _session.sessionId(), {DocumentRevisionKey::objectModel("Target")})),
                 Base::RuntimeError);
    EXPECT_THROW(static_cast<void>(_document->collaborationService().prepareEdit(
                     _session.sessionId(),
                     "transaction-preparation",
                     intent("Must Not Prepare"),
                     "native-test")),
                 Base::RuntimeError);
    _document->abortTransaction();
}

TEST_F(DocumentCollaborationServiceTest, postconditionFailureRestoresWithoutPublication)
{
    auto prepared = prepare("postcondition-failure", "Transient", "postcondition-failure");
    const auto modelKey = DocumentRevisionKey::objectModel("Target");
    const auto before = _document->collaborationRevisions().current(modelKey);

    const auto result =
        _document->collaborationService().commitEdit(_session.sessionId(), prepared);
    EXPECT_EQ(result.status, DocumentCommitStatus::PostconditionFailed);
    EXPECT_EQ(_target->Label.getStrValue(), "Before");
    EXPECT_EQ(_document->collaborationRevisions().current(modelKey), before);
}

TEST_F(DocumentCollaborationServiceTest, sameObjectPreparedEditsConflictExactlyOnce)
{
    auto first = prepare("first", "First");
    auto stale = prepare("stale", "Stale");

    const auto firstResult =
        _document->collaborationService().commitEdit(_session.sessionId(), first);
    const auto staleResult =
        _document->collaborationService().commitEdit(_session.sessionId(), stale);
    EXPECT_TRUE(firstResult.committed());
    EXPECT_EQ(staleResult.status, DocumentCommitStatus::Conflict);
    EXPECT_EQ(_target->Label.getStrValue(), "First");
    EXPECT_FALSE(staleResult.conflicts.empty());
}

TEST_F(DocumentCollaborationServiceTest, deleteVersusWriteRejectsBeforeApply)
{
    auto stale = prepare("delete-versus-write", "Must Not Apply");
    _document->removeObject("Target");

    const auto result =
        _document->collaborationService().commitEdit(_session.sessionId(), stale);
    EXPECT_EQ(result.status, DocumentCommitStatus::Conflict);
    EXPECT_EQ(_document->getObject("Target"), nullptr);
}

TEST_F(DocumentCollaborationServiceTest,
       wildcardMutationsConflictWhileTypedStructureRequiresRecomputeFirst)
{
    auto expectOneRejectedEdit = [&](std::string operationId, auto&& mutate) {
        _document->recompute();
        auto stale = prepare(std::move(operationId), "Must Not Apply");
        std::forward<decltype(mutate)>(mutate)();
        const auto result =
            _document->collaborationService().commitEdit(_session.sessionId(), stale);
        EXPECT_EQ(result.status, DocumentCommitStatus::Conflict);
        EXPECT_EQ(_target->Label.getStrValue(), "Before");
    };
    auto expectTypedMutationRequiresRecompute =
        [&](std::string operationId, auto&& mutate) {
            _document->recompute();
            auto pending = prepare(operationId, "Must Not Apply");
            std::forward<decltype(mutate)>(mutate)();
            const auto busy =
                _document->collaborationService().commitEdit(_session.sessionId(), pending);
            EXPECT_EQ(busy.status, DocumentCommitStatus::Busy);
            _document->recompute();
            const auto stale =
                _document->collaborationService().commitEdit(_session.sessionId(), pending);
            EXPECT_EQ(stale.status, DocumentCommitStatus::Conflict);
            EXPECT_EQ(_target->Label.getStrValue(), "Before");
        };

    auto* namespaceObject = _document->addObject<FeatureTest>("NamespaceMember");
    ASSERT_NE(namespaceObject, nullptr);

    auto* group = _document->addObject<DocumentObjectGroup>("Group");
    auto* firstMember = _document->addObject<FeatureTest>("FirstMember");
    auto* secondMember = _document->addObject<FeatureTest>("SecondMember");
    ASSERT_NE(group, nullptr);
    expectTypedMutationRequiresRecompute(
        "membership", [&] { group->addObject(firstMember); });
    expectTypedMutationRequiresRecompute("order", [&] {
        group->addObject(secondMember);
        group->removeObject(firstMember);
        group->addObject(firstMember);
    });

    expectOneRejectedEdit("tip", [&] { _document->Tip.setValue(namespaceObject); });

    auto* linkOwner = _document->addObject<FeatureTest>("LinkOwner");
    auto* link = dynamic_cast<PropertyLink*>(
        linkOwner->addDynamicProperty("App::PropertyLink", "TargetLink"));
    ASSERT_NE(link, nullptr);
    expectTypedMutationRequiresRecompute(
        "link", [&] { link->setValue(namespaceObject); });
}

TEST_F(DocumentCollaborationServiceTest, cancellationRejectsPreparedCommit)
{
    auto prepared = prepare("cancelled", "After");
    ASSERT_TRUE(_document->collaborationService().cancelEdit(_session.sessionId()));

    const auto result =
        _document->collaborationService().commitEdit(_session.sessionId(), prepared);
    EXPECT_EQ(result.status, DocumentCommitStatus::Cancelled);
    EXPECT_EQ(_target->Label.getStrValue(), "Before");
}

TEST_F(DocumentCollaborationServiceTest, queuedCancellationWinsBeforeCommitAdmission)
{
    auto prepared = prepare("queued-cancellation", "Must Not Apply");
    HookBarrier barrier;
    Internal::DocumentCollaborationServiceTestAccess::setPostLifecycleAdmissionHook(
        &HookBarrier::invoke);
    auto future = std::async(std::launch::async, [&] {
        return _document->collaborationService().commitEdit(_session.sessionId(), prepared);
    });
    ASSERT_TRUE(barrier.waitUntilEntered());
    // cancelEdit also constructs LifecyclePin; clear the blocking hook first or the
    // test thread re-enters HookBarrier::invoke while the owner is already waiting
    // for release (deadlock). Cancel still wins: session is marked before release.
    Internal::DocumentCollaborationServiceTestAccess::setPostLifecycleAdmissionHook(nullptr);
    ASSERT_TRUE(_document->collaborationService().cancelEdit(_session.sessionId(), "queued"));
    barrier.release();

    const auto result = future.get();
    EXPECT_EQ(result.status, DocumentCommitStatus::Cancelled);
    EXPECT_EQ(_target->Label.getStrValue(), "Before");
}

TEST_F(DocumentCollaborationServiceTest, queuedCancellationWinsBeforeStableReadAdmission)
{
    // beginEditSession also pins; open sessions before installing the blocking hook or
    // the test thread deadlocks inside beginEditSession waiting for its own release.
    const auto snapshotSession =
        _document->collaborationService().beginEditSession("queued snapshot");
    const auto prepareSession =
        _document->collaborationService().beginEditSession("queued preparation");
    const auto preparedIntent = intent("Must Not Prepare");

    HookBarrier barrier;
    Internal::DocumentCollaborationServiceTestAccess::setPostLifecycleAdmissionHook(
        &HookBarrier::invoke);
    auto snapshotFuture = std::async(std::launch::async, [&] {
        return _document->collaborationService().snapshotForEdit(
            snapshotSession.sessionId(), {DocumentRevisionKey::objectModel("Target")});
    });
    ASSERT_TRUE(barrier.waitUntilEntered());
    Internal::DocumentCollaborationServiceTestAccess::setPostLifecycleAdmissionHook(nullptr);
    ASSERT_TRUE(_document->collaborationService().cancelEdit(snapshotSession.sessionId()));
    barrier.release();
    EXPECT_THROW(static_cast<void>(snapshotFuture.get()), Base::RuntimeError);

    barrier.reset();
    Internal::DocumentCollaborationServiceTestAccess::setPostLifecycleAdmissionHook(
        &HookBarrier::invoke);
    auto prepareFuture = std::async(std::launch::async, [&] {
        return _document->collaborationService().prepareEdit(prepareSession.sessionId(),
                                                             "queued-preparation",
                                                             preparedIntent,
                                                             "native-test");
    });
    ASSERT_TRUE(barrier.waitUntilEntered());
    Internal::DocumentCollaborationServiceTestAccess::setPostLifecycleAdmissionHook(nullptr);
    ASSERT_TRUE(_document->collaborationService().cancelEdit(prepareSession.sessionId()));
    barrier.release();
    EXPECT_THROW(static_cast<void>(prepareFuture.get()), Base::RuntimeError);
}

TEST_F(DocumentCollaborationServiceTest, staleDocumentPrecedesCancelledSession)
{
    const auto foreignName =
        App::GetApplication().getUniqueDocumentName("foreignCollaborationService");
    auto* foreign = App::GetApplication().newDocument(foreignName.c_str(), "Foreign service test");
    auto* foreignTarget = foreign->addObject<FeatureTest>("Target");
    ASSERT_NE(foreignTarget, nullptr);
    foreignTarget->Label.setValue("Foreign Before");
    foreign->recompute();
    const auto foreignSession = foreign->collaborationService().beginEditSession("foreign actor");
    auto foreignEdit = foreign->collaborationService().prepareEdit(foreignSession.sessionId(),
                                                                   "foreign-edit",
                                                                   intent("Foreign After"),
                                                                   "native-test");
    ASSERT_TRUE(_document->collaborationService().cancelEdit(_session.sessionId()));

    const auto result =
        _document->collaborationService().commitEdit(_session.sessionId(), foreignEdit);
    EXPECT_EQ(result.status, DocumentCommitStatus::StaleDocument);
    EXPECT_EQ(_target->Label.getStrValue(), "Before");
    EXPECT_EQ(foreignTarget->Label.getStrValue(), "Foreign Before");

    App::GetApplication().closeDocument(foreignName.c_str());
}

TEST_F(DocumentCollaborationServiceTest, rollbackPublishesNoPropertyOrObjectNotifications)
{
    auto prepared = prepare("silent-rollback", "Transient", "apply-failure");
    int documentChanged = 0;
    int objectBefore = 0;
    int objectChanged = 0;
    auto documentConnection = _document->signalChangedObject.connect(
        [&](const DocumentObject&, const Property&) { ++documentChanged; });
    auto beforeConnection = _target->signalBeforeChange.connect(
        [&](const DocumentObject&, const Property&) { ++objectBefore; });
    auto changedConnection = _target->signalChanged.connect(
        [&](const DocumentObject&, const Property&) { ++objectChanged; });

    const auto result =
        _document->collaborationService().commitEdit(_session.sessionId(), prepared);
    EXPECT_EQ(result.status, DocumentCommitStatus::ApplyFailed);
    EXPECT_EQ(documentChanged, 0);
    EXPECT_EQ(objectBefore, 0);
    EXPECT_EQ(objectChanged, 0);
}

TEST_F(DocumentCollaborationServiceTest, structuralAndSchemaMutationRejectBeforeVisibility)
{
    int created = 0;
    int deleted = 0;
    auto createdConnection = _document->signalNewObject.connect(
        [&](const DocumentObject&) { ++created; });
    auto deletedConnection = _document->signalDeletedObject.connect(
        [&](const DocumentObject&) { ++deleted; });

    auto structural = prepare("structural", "unused", "structural-add");
    const auto structuralResult =
        _document->collaborationService().commitEdit(_session.sessionId(), structural);
    EXPECT_EQ(structuralResult.status, DocumentCommitStatus::ApplyFailed);
    EXPECT_EQ(_document->getObject("Transient"), nullptr);
    EXPECT_EQ(created, 0);
    EXPECT_EQ(deleted, 0);

    const auto wildcard = DocumentRevisionKey::unknownModelMutation();
    const auto wildcardBefore =
        _document->collaborationRevisions().current(wildcard);
    auto removal = prepare("structural-remove", "unused", "structural-remove");
    const auto removalResult =
        _document->collaborationService().commitEdit(_session.sessionId(), removal);
    EXPECT_EQ(removalResult.status, DocumentCommitStatus::ApplyFailed);
    EXPECT_EQ(_document->getObject("Target"), _target);
    EXPECT_EQ(_document->collaborationRevisions().current(wildcard), wildcardBefore);
    EXPECT_EQ(created, 0);
    EXPECT_EQ(deleted, 0);

    auto schema = prepare("schema", "unused", "schema-add");
    const auto schemaResult =
        _document->collaborationService().commitEdit(_session.sessionId(), schema);
    EXPECT_EQ(schemaResult.status, DocumentCommitStatus::ApplyFailed);
    EXPECT_EQ(_target->getPropertyByName("Transient"), nullptr);
    EXPECT_EQ(created, 0);
    EXPECT_EQ(deleted, 0);

    auto documentSchema =
        prepare("document-schema", "unused", "document-schema-add");
    const auto documentSchemaResult =
        _document->collaborationService().commitEdit(_session.sessionId(), documentSchema);
    EXPECT_EQ(documentSchemaResult.status, DocumentCommitStatus::ApplyFailed);
    EXPECT_EQ(_document->getPropertyByName("TransientDocumentProperty"), nullptr);
    EXPECT_EQ(created, 0);
    EXPECT_EQ(deleted, 0);
}

TEST_F(DocumentCollaborationServiceTest, structuralGrantPreconditionsHaveDistinctDiagnostics)
{
    using Access = Internal::DocumentStructuralCompatibilityTestAccess;

    EXPECT_NE(Access::grantDiagnostic(*_document).find("notification barrier"),
              std::string::npos);
    EXPECT_NE(Access::withoutTransaction(*_document).find("native transaction"),
              std::string::npos);
    EXPECT_NE(Access::withoutRevisionSuppression(*_document).find("publication suppression"),
              std::string::npos);
    EXPECT_NE(Access::withForeignStableRead(*_document).find("foreign stable read"),
              std::string::npos);
    EXPECT_NE(Access::duringAtomicPresentationAudit(*_document).find(
                  "atomic presentation audit"),
              std::string::npos);
    EXPECT_NE(Access::reentrant(*_document).find("not reentrant"),
              std::string::npos);

    auto ownerDiagnostic = std::async(std::launch::async, [&] {
        return Access::grantDiagnosticOnCallingThread(*_document);
    });
    EXPECT_NE(ownerDiagnostic.get().find("owner thread"), std::string::npos);
}

TEST_F(DocumentCollaborationServiceTest, poisonedDocumentCannotAcquireStructuralGrant)
{
    const auto diagnostic =
        Internal::DocumentStructuralCompatibilityTestAccess::onPoisonedDocument(*_document);
    EXPECT_NE(diagnostic.find("poisoned document"), std::string::npos);
}

TEST_F(DocumentCollaborationServiceTest, clearDocumentRejectsBeforeSignalsOrObjectLoss)
{
    int applicationDeleted = 0;
    int applicationCreated = 0;
    auto deletedConnection = GetApplication().signalDeleteDocument.connect(
        [&](const Document& document) {
            if (&document == _document) {
                ++applicationDeleted;
            }
        });
    auto createdConnection = GetApplication().signalNewDocument.connect(
        [&](const Document& document, bool) {
            if (&document == _document) {
                ++applicationCreated;
            }
        });

    auto prepared = prepare("clear-document", "unused", "clear-document");
    const auto result =
        _document->collaborationService().commitEdit(_session.sessionId(), prepared);

    EXPECT_EQ(result.status, DocumentCommitStatus::ApplyFailed);
    EXPECT_EQ(_document->getObject("Target"), _target);
    EXPECT_EQ(_document->getObjects().size(), 1U);
    EXPECT_EQ(applicationDeleted, 0);
    EXPECT_EQ(applicationCreated, 0);
    deletedConnection.disconnect();
    createdConnection.disconnect();
}

TEST_F(DocumentCollaborationServiceTest, recomputeFailureRestoresPreparedMutation)
{
    auto prepared = prepare("recompute-failure", "unused", "recompute-failure");
    const auto modelKey = DocumentRevisionKey::objectModel("Target");
    const auto before = _document->collaborationRevisions().current(modelKey);
    ASSERT_EQ(static_cast<FeatureTest*>(_target)->ExceptionType.getValue(), 0);

    const auto result =
        _document->collaborationService().commitEdit(_session.sessionId(), prepared);
    EXPECT_EQ(result.status, DocumentCommitStatus::RecomputeFailed);
    EXPECT_EQ(static_cast<FeatureTest*>(_target)->ExceptionType.getValue(), 0);
    EXPECT_EQ(_document->collaborationRevisions().current(modelKey), before);
}

TEST_F(DocumentCollaborationServiceTest, recomputeFailureMessageNamesInvalidObject)
{
    auto prepared = prepare("recompute-failure", "unused", "recompute-failure");
    ASSERT_EQ(static_cast<FeatureTest*>(_target)->ExceptionType.getValue(), 0);

    const auto result =
        _document->collaborationService().commitEdit(_session.sessionId(), prepared);

    EXPECT_EQ(result.status, DocumentCommitStatus::RecomputeFailed);
    // Enriched message from DocumentCommitCoordinator::commitOnDocumentThread
    // must name the invalid object and carry its failure-time description
    // (FeatureTest ExceptionType=1 throws std::runtime_error("Test Exception")).
    EXPECT_NE(result.message.find("Target"), std::string::npos) << result.message;
    EXPECT_NE(result.message.find("Test Exception"), std::string::npos) << result.message;
    EXPECT_EQ(result.message.rfind("document recompute reported an object error", 0), 0)
        << result.message;
}

TEST_F(DocumentCollaborationServiceTest, pendingRecomputeOutsidePreparedClosureReturnsBusy)
{
    auto* unrelated = _document->addObject<FeatureTest>("Unrelated");
    ASSERT_NE(unrelated, nullptr);
    _document->recompute();
    auto prepared = prepare("clean-boundary", "Must Not Apply");
    // Inject scheduler state without changing any semantic revision: the
    // coordinator must still reject document-wide recompute from this boundary.
    unrelated->setStatus(ObjectStatus::Touch, true);
    ASSERT_TRUE(_document->mustExecute());
    const auto targetModel = DocumentRevisionKey::objectModel("Target");
    const auto targetRevisionBefore =
        _document->collaborationRevisions().current(targetModel);

    const auto result =
        _document->collaborationService().commitEdit(_session.sessionId(), prepared);

    EXPECT_EQ(result.status, DocumentCommitStatus::Busy);
    EXPECT_EQ(_target->Label.getStrValue(), "Before");
    EXPECT_EQ(_document->collaborationRevisions().current(targetModel),
              targetRevisionBefore);
    EXPECT_TRUE(result.publishedRevisions.empty());
}

TEST_F(DocumentCollaborationServiceTest, reentrantObserverCommitReturnsBusy)
{
    auto outer = prepare("outer", "Outer");
    auto nested = prepare("nested", "Nested");
    std::optional<DocumentCommitResult> nestedResult;
    auto connection = _document->signalChangedObject.connect(
        [&](const DocumentObject&, const Property&) {
            if (!nestedResult) {
                nestedResult.emplace(
                    _document->collaborationService().commitEdit(_session.sessionId(), nested));
            }
        });

    const auto outerResult =
        _document->collaborationService().commitEdit(_session.sessionId(), outer);
    EXPECT_TRUE(outerResult.committed());
    ASSERT_TRUE(nestedResult.has_value());
    EXPECT_EQ(nestedResult->status, DocumentCommitStatus::Busy)
        << nestedResult->message;
    EXPECT_EQ(_target->Label.getStrValue(), "Outer");
}

TEST_F(DocumentCollaborationServiceTest, offOwnerCommitSucceedsViaExecutionLane)
{
    // Documents own a DocumentExecutionLane; off-owner commitEdit hops to the
    // owner instead of returning Unsupported (pre-lane MainThreadSignal-only path).
    ASSERT_NE(_document->executionLane(), nullptr);
    auto prepared = prepare("off-owner", "Worker");
    auto future = std::async(std::launch::async, [&] {
        return _document->collaborationService().commitEdit(_session.sessionId(), prepared);
    });

    const auto result = future.get();
    EXPECT_TRUE(result.committed()) << result.message;
    EXPECT_EQ(_target->Label.getStrValue(), "Worker");
}

TEST_F(DocumentCollaborationServiceTest, offOwnerSnapshotAndPreparationSucceedViaExecutionLane)
{
    ASSERT_NE(_document->executionLane(), nullptr);
    auto snapshotFuture = std::async(std::launch::async, [&] {
        return _document->collaborationService().snapshotForEdit(
            _session.sessionId(), {DocumentRevisionKey::objectModel("Target")});
    });
    EXPECT_NO_THROW(static_cast<void>(snapshotFuture.get()));

    const auto preparedIntent = intent("Worker");
    auto prepareFuture = std::async(std::launch::async, [&] {
        return _document->collaborationService().prepareEdit(_session.sessionId(),
                                                             "worker-prepare",
                                                             preparedIntent,
                                                             "native-test");
    });
    EXPECT_NO_THROW(static_cast<void>(prepareFuture.get()));
    EXPECT_EQ(_target->Label.getStrValue(), "Before");
}

TEST_F(DocumentCollaborationServiceTest, laneSerializesConcurrentAdmissionsOnOwnerThread)
{
    // invokeCollaborationOnDocumentThread prefers the execution lane over
    // MainThreadSignal hooks, so BlockingTestDispatcher::runOne would deadlock
    // waiting for a queue that never fills.
    auto* lane = _document->executionLane();
    ASSERT_NE(lane, nullptr);
    const auto ownerId = lane->ownerThreadId();

    auto* other = _document->addObject<FeatureTest>("Other");
    other->Label.setValue("BeforeOther");
    _document->recompute();
    auto first = prepare("thread-first", "First", "record-thread", "Target");
    auto second = prepare("thread-second", "Second", "record-thread", "Other");
    {
        std::lock_guard lock(InstrumentationMutex);
        ApplyThreads.clear();
    }

    auto firstFuture = std::async(std::launch::async, [&] {
        return _document->collaborationService().commitEdit(_session.sessionId(), first);
    });
    auto secondFuture = std::async(std::launch::async, [&] {
        return _document->collaborationService().commitEdit(_session.sessionId(), second);
    });

    const auto firstResult = firstFuture.get();
    const auto secondResult = secondFuture.get();
    EXPECT_TRUE(firstResult.committed()) << firstResult.message;
    EXPECT_TRUE(secondResult.committed()) << secondResult.message;
    EXPECT_EQ(_target->Label.getStrValue(), "First");
    EXPECT_EQ(other->Label.getStrValue(), "Second");
    std::lock_guard lock(InstrumentationMutex);
    ASSERT_EQ(ApplyThreads.size(), 2U);
    EXPECT_EQ(ApplyThreads[0], ownerId);
    EXPECT_EQ(ApplyThreads[1], ownerId);
}

TEST_F(DocumentCollaborationServiceTest,
       atomicPresentationPrivateCommitStepIsExactOnceAndCannotRunOutsideBoundary)
{
    auto& service = _document->collaborationService();
    const auto inactive =
        Internal::DocumentCollaborationServiceTestAccess::commitAtomic(service);
    EXPECT_FALSE(inactive.committed);

    std::optional<CollaborationAtomicCommitPointResult> first;
    std::optional<CollaborationAtomicCommitPointResult> second;
    const bool visibilityBefore = _target->Visibility.getValue();
    const std::vector<CollaborationAtomicPresentationWrite> allowedWrites {
        {_document->collaborationObjectIdentity(*_target), "Visibility"}};
    const auto result = Internal::DocumentCollaborationServiceTestAccess::serializeAtomic(
        service,
        [&] {
            _target->Visibility.setValue(!visibilityBefore);
            first.emplace(
                Internal::DocumentCollaborationServiceTestAccess::commitAtomic(service));
            second.emplace(
                Internal::DocumentCollaborationServiceTestAccess::commitAtomic(service));
        },
        allowedWrites);

    EXPECT_TRUE(result.committed()) << result.message;
    ASSERT_TRUE(first.has_value());
    ASSERT_TRUE(second.has_value());
    EXPECT_TRUE(first->committed) << first->diagnostic;
    EXPECT_FALSE(second->committed);
    EXPECT_NE(second->diagnostic.find("more than once"), std::string::npos);
    EXPECT_EQ(_target->Visibility.getValue(), !visibilityBefore);
    const auto after =
        Internal::DocumentCollaborationServiceTestAccess::commitAtomic(service);
    EXPECT_FALSE(after.committed);
}

TEST_F(DocumentCollaborationServiceTest,
       atomicPresentationCannotBorrowStructuralCompatibilityAuthority)
{
    auto& service = _document->collaborationService();
    const auto wildcard = DocumentRevisionKey::unknownModelMutation();
    const auto revisionBefore = _document->collaborationRevisions().current(wildcard);

    const auto result = Internal::DocumentCollaborationServiceTestAccess::serializeAtomic(
        service,
        [&] { static_cast<void>(_document->addObject<FeatureTest>("AtomicTransient")); });

    EXPECT_EQ(result.status, DocumentCommitStatus::ApplyFailed);
    EXPECT_EQ(_document->getObject("AtomicTransient"), nullptr);
    EXPECT_EQ(_document->collaborationRevisions().current(wildcard), revisionBefore);
}

TEST_F(DocumentCollaborationServiceTest,
       atomicPresentationMissingPrivateCommitStepRollsBackAndPublishesNothing)
{
    auto& service = _document->collaborationService();
    const bool visibilityBefore = _target->Visibility.getValue();
    const auto wildcard = DocumentRevisionKey::unknownModelMutation();
    const auto revisionBefore = _document->collaborationRevisions().current(wildcard);
    const std::vector<CollaborationAtomicPresentationWrite> allowedWrites {
        {_document->collaborationObjectIdentity(*_target), "Visibility"}};
    int observerCalls = 0;
    auto observer = _document->signalChangedObject.connect(
        [&](const DocumentObject&, const Property&) { ++observerCalls; });

    const auto result = Internal::DocumentCollaborationServiceTestAccess::serializeAtomic(
        service,
        [&] { _target->Visibility.setValue(!visibilityBefore); },
        allowedWrites);

    EXPECT_EQ(result.status, DocumentCommitStatus::ApplyFailed);
    EXPECT_EQ(_target->Visibility.getValue(), visibilityBefore);
    EXPECT_EQ(_document->collaborationRevisions().current(wildcard), revisionBefore);
    EXPECT_EQ(observerCalls, 0);
    observer.disconnect();
}

TEST_F(DocumentCollaborationServiceTest,
       atomicPresentationExceptionBeforePrivateCommitRollsBack)
{
    auto& service = _document->collaborationService();
    const bool visibilityBefore = _target->Visibility.getValue();
    const std::vector<CollaborationAtomicPresentationWrite> allowedWrites {
        {_document->collaborationObjectIdentity(*_target), "Visibility"}};

    const auto result = Internal::DocumentCollaborationServiceTestAccess::serializeAtomic(
        service,
        [&] {
            _target->Visibility.setValue(!visibilityBefore);
            throw std::runtime_error("injected pre-commit failure");
        },
        allowedWrites);

    EXPECT_EQ(result.status, DocumentCommitStatus::ApplyFailed);
    EXPECT_NE(result.message.find("injected pre-commit failure"), std::string::npos);
    EXPECT_EQ(_target->Visibility.getValue(), visibilityBefore);
}

TEST_F(DocumentCollaborationServiceTest,
       atomicPresentationExceptionAfterPrivateCommitPoisonsFurtherCommits)
{
    auto& service = _document->collaborationService();
    const bool visibilityBefore = _target->Visibility.getValue();
    std::optional<CollaborationAtomicCommitPointResult> committed;
    const std::vector<CollaborationAtomicPresentationWrite> allowedWrites {
        {_document->collaborationObjectIdentity(*_target), "Visibility"}};

    const auto result = Internal::DocumentCollaborationServiceTestAccess::serializeAtomic(
        service,
        [&] {
            _target->Visibility.setValue(!visibilityBefore);
            committed.emplace(
                Internal::DocumentCollaborationServiceTestAccess::commitAtomic(service));
            throw std::runtime_error("injected post-commit failure");
        },
        allowedWrites);

    ASSERT_TRUE(committed.has_value());
    ASSERT_TRUE(committed->committed) << committed->diagnostic;
    EXPECT_EQ(result.status, DocumentCommitStatus::RollbackFailed);
    EXPECT_EQ(_target->Visibility.getValue(), !visibilityBefore);
    const auto rejected = Internal::DocumentCollaborationServiceTestAccess::serializeAtomic(
        service, [] {});
    EXPECT_EQ(rejected.status, DocumentCommitStatus::RollbackFailed);
}

TEST_F(DocumentCollaborationServiceTest,
       atomicPresentationRejectsVisibilityOutsideDeclaredStableIdentity)
{
    auto& service = _document->collaborationService();
    auto* other = _document->addObject<FeatureTest>("OtherVisibilityTarget");
    ASSERT_NE(other, nullptr);
    const bool otherBefore = other->Visibility.getValue();
    std::optional<CollaborationAtomicCommitPointResult> privateCommit;
    const std::vector<CollaborationAtomicPresentationWrite> allowedWrites {
        {_document->collaborationObjectIdentity(*_target), "Visibility"}};

    const auto result = Internal::DocumentCollaborationServiceTestAccess::serializeAtomic(
        service,
        [&] {
            other->Visibility.setValue(!otherBefore);
            privateCommit.emplace(
                Internal::DocumentCollaborationServiceTestAccess::commitAtomic(service));
        },
        allowedWrites);

    ASSERT_TRUE(privateCommit.has_value());
    EXPECT_FALSE(privateCommit->committed);
    EXPECT_NE(privateCommit->diagnostic.find("undeclared"), std::string::npos);
    EXPECT_EQ(result.status, DocumentCommitStatus::ApplyFailed);
    EXPECT_EQ(other->Visibility.getValue(), otherBefore);
}

TEST_F(DocumentCollaborationServiceTest, labelRenameWithoutReferencesIsOneUndoStep)
{
    const auto undos = _document->getAvailableUndos();
    const auto result = _document->collaborationService().commitCompatibilityMutation(
        {}, [&] { _target->Label.setValue("After"); });
    ASSERT_TRUE(result.committed()) << result.message;
    EXPECT_EQ(_document->getAvailableUndos(), undos + 1);
    ASSERT_TRUE(_document->undo());
    EXPECT_EQ(_target->Label.getStrValue(), "Before");
    ASSERT_TRUE(_document->redo());
    EXPECT_EQ(_target->Label.getStrValue(), "After");
}

TEST_F(DocumentCollaborationServiceTest, labelRenameUpdatesExpressionInOneUndoStep)
{
    auto* dependent = _document->addObject<FeatureTest>("Dependent");
    dependent->setExpression(ObjectIdentifier::parse(dependent, "Float"),
                            Expression::parse(dependent, "<<Before>>.Float + 1"));
    _document->recompute();
    const auto undos = _document->getAvailableUndos();
    const auto result = _document->collaborationService().commitCompatibilityMutation(
        {}, [&] { _target->Label.setValue("After"); });
    ASSERT_TRUE(result.committed()) << result.message;
    const auto expression = [&] {
        return dependent->getExpression(ObjectIdentifier::parse(dependent, "Float"))
            .expression->toString();
    };
    EXPECT_EQ(_target->Label.getStrValue(), "After");
    EXPECT_NE(expression().find("<<After>>"), std::string::npos);
    EXPECT_EQ(_document->getAvailableUndos(), undos + 1);
    ASSERT_TRUE(_document->undo());
    EXPECT_EQ(_target->Label.getStrValue(), "Before");
    EXPECT_NE(expression().find("<<Before>>"), std::string::npos);
    ASSERT_TRUE(_document->redo());
    EXPECT_EQ(_target->Label.getStrValue(), "After");
    EXPECT_NE(expression().find("<<After>>"), std::string::npos);
}

TEST_F(DocumentCollaborationServiceTest, labelRenameUpdatesSavedExternalExpression)
{
    const auto name = App::GetApplication().getUniqueDocumentName("LabelDependent");
    auto* foreign = App::GetApplication().newDocument(name.c_str());
    auto close = Base::ScopeGuard([&] { App::GetApplication().closeDocument(name.c_str()); });
    auto* dependent = foreign->addObject<FeatureTest>("Dependent");
    const auto sourceFile = std::string("/tmp/") + _documentName + ".FCStd";
    const auto dependentFile = std::string("/tmp/") + name + ".FCStd";
    ASSERT_TRUE(_document->saveAs(sourceFile.c_str()));
    ASSERT_TRUE(foreign->saveAs(dependentFile.c_str()));
    dependent->setExpression(ObjectIdentifier::parse(dependent, "Float"),
                            Expression::parse(dependent, _documentName + "#<<Before>>.Float + 1"));
    foreign->recompute();
    const auto revision = foreign->collaborationRevisions().current(
        DocumentRevisionKey::unknownModelMutation());
    bool observed = false;
    auto connection = foreign->signalChangedObject.connect(
        [&](const DocumentObject&, const Property&) { observed = true; });
    const auto result = _document->collaborationService().commitCompatibilityMutationWithPostcondition(
        {}, [&] { _target->Label.setValue("After"); }, [&] { return !observed; });
    connection.disconnect();
    ASSERT_TRUE(result.committed()) << result.message;
    EXPECT_TRUE(observed);
    EXPECT_NE(dependent->getExpression(ObjectIdentifier::parse(dependent, "Float"))
                  .expression->toString().find("<<After>>"), std::string::npos);
    EXPECT_EQ(foreign->collaborationRevisions().current(
                  DocumentRevisionKey::unknownModelMutation()), revision + 1);
    EXPECT_EQ(foreign->getTransactionID(true), _document->getTransactionID(true));
}

TEST_F(DocumentCollaborationServiceTest, labelRenameExternalEffectsRollbackWithSource)
{
    const auto name = App::GetApplication().getUniqueDocumentName("LabelRollbackDependent");
    auto* foreign = App::GetApplication().newDocument(name.c_str());
    auto close = Base::ScopeGuard([&] { App::GetApplication().closeDocument(name.c_str()); });
    auto* dependent = foreign->addObject<FeatureTest>("Dependent");
    ASSERT_TRUE(_document->saveAs((std::string("/tmp/") + _documentName + ".FCStd").c_str()));
    ASSERT_TRUE(foreign->saveAs((std::string("/tmp/") + name + ".FCStd").c_str()));
    dependent->setExpression(ObjectIdentifier::parse(dependent, "Float"),
                            Expression::parse(dependent, _documentName + "#<<Before>>.Float + 1"));
    foreign->recompute();
    const auto undos = foreign->getAvailableUndos();
    const auto revision = foreign->collaborationRevisions().current(
        DocumentRevisionKey::unknownModelMutation());
    const auto result = _document->collaborationService().commitCompatibilityMutationWithPostcondition(
        {}, [&] { _target->Label.setValue("After"); }, [] { return false; });
    EXPECT_EQ(result.status, DocumentCommitStatus::PostconditionFailed) << result.message;
    EXPECT_EQ(_target->Label.getStrValue(), "Before");
    EXPECT_NE(dependent->getExpression(ObjectIdentifier::parse(dependent, "Float"))
                  .expression->toString().find("<<Before>>"), std::string::npos);
    EXPECT_EQ(foreign->getAvailableUndos(), undos);
    EXPECT_EQ(foreign->collaborationRevisions().current(
                  DocumentRevisionKey::unknownModelMutation()), revision);
}

TEST_F(DocumentCollaborationServiceTest, labelRenameRefusesBusyExternalOwnerBeforeItsMutation)
{
    const auto name = App::GetApplication().getUniqueDocumentName("LabelBusyDependent");
    auto* foreign = App::GetApplication().newDocument(name.c_str());
    auto close = Base::ScopeGuard([&] { App::GetApplication().closeDocument(name.c_str()); });
    auto* dependent = foreign->addObject<FeatureTest>("Dependent");
    ASSERT_TRUE(_document->saveAs((std::string("/tmp/") + _documentName + ".FCStd").c_str()));
    ASSERT_TRUE(foreign->saveAs((std::string("/tmp/") + name + ".FCStd").c_str()));
    dependent->setExpression(ObjectIdentifier::parse(dependent, "Float"),
                            Expression::parse(dependent, _documentName + "#<<Before>>.Float + 1"));
    foreign->recompute();
    foreign->openTransaction("Keep this pending edit");
    dependent->String.setValue("Pending edit");
    const auto undos = foreign->getAvailableUndos();
    const auto result = _document->collaborationService().commitCompatibilityMutation(
        {}, [&] { _target->Label.setValue("After"); });
    EXPECT_EQ(result.status, DocumentCommitStatus::ApplyFailed) << result.message;
    EXPECT_NE(result.message.find("has active work; retry after it ends"), std::string::npos);
    EXPECT_NE(result.message.find("stable read blocked or mustExecute"), std::string::npos);
    EXPECT_EQ(_target->Label.getStrValue(), "Before");
    EXPECT_NE(dependent->getExpression(ObjectIdentifier::parse(dependent, "Float"))
                  .expression->toString().find("<<Before>>"), std::string::npos);
    EXPECT_EQ(dependent->String.getStrValue(), "Pending edit");
    EXPECT_EQ(foreign->getAvailableUndos(), undos);
    foreign->abortTransaction();
}

TEST_F(DocumentCollaborationServiceTest, labelReferenceAdmissionReportsBusyReasons)
{
    const auto name = App::GetApplication().getUniqueDocumentName("LabelAdmissionReasons");
    auto* foreign = App::GetApplication().newDocument(name.c_str());
    auto close = Base::ScopeGuard([&] { App::GetApplication().closeDocument(name.c_str()); });
    auto* dependent = foreign->addObject<FeatureTest>("Target");
    foreign->recompute();
    ASSERT_FALSE(foreign->mustExecute());
    ASSERT_NE(_document->executionLane(), nullptr);

    // Exercise admission in a real prepared context, without changing either model.
    const auto expectRefusal = [&](const char* reason) {
        try {
            _document->executionLane()->dispatchToOwner([&] {
                Internal::LabelReferenceUpdatesTestAccess::admit(*_document, dependent->Float);
            });
            ADD_FAILURE() << "Expected refusal: " << reason;
        }
        catch (const Base::RuntimeError& error) {
            EXPECT_NE(std::string(error.what()).find(std::string("retry after it ends (") + reason + ")"),
                      std::string::npos) << error.what();
        }
    };

    {
        std::promise<void> locked;
        auto lockedFuture = locked.get_future();
        std::promise<void> release;
        auto releaseFuture = release.get_future();
        std::jthread holder([&] {
            std::unique_lock lock(
                Internal::DocumentCollaborationConcurrencyTestAccess::commitMutex(*foreign));
            locked.set_value();
            releaseFuture.wait();
        });
        auto unlock = Base::ScopeGuard([&] { release.set_value(); });
        ASSERT_EQ(lockedFuture.wait_for(tests::scaledTimeout(std::chrono::seconds(5))),
                  std::future_status::ready);
        expectRefusal("commit admission unavailable");
    }
    {
        Internal::DocumentCollaborationConcurrencyTestAccess::beginStableRead(*foreign);
        auto finish = Base::ScopeGuard([&] {
            Internal::DocumentCollaborationConcurrencyTestAccess::finishStableRead(*foreign);
        });
        expectRefusal("lifecycle mutation blocked");
    }
    {
        foreign->setStatus(Document::Restoring, true);
        auto restore = Base::ScopeGuard([&] { foreign->setStatus(Document::Restoring, false); });
        expectRefusal("document is restoring");
    }
    {
        DocumentRecomputeFeatureRequest feature;
        feature.featureId = "Target";
        feature.operationId = "label-admission-pending-work";
        feature.intent = detachedIntent("Uncommitted result");
        feature.provenance = "label-admission-pending-work";
        DocumentRecomputeRequest request;
        request.coalescingKey = "label-admission-pending-work";
        request.features.push_back(std::move(feature));
        const auto id = foreign->recomputeCoordinator().submit(std::move(request));
        auto cancel = Base::ScopeGuard([&] {
            static_cast<void>(foreign->recomputeCoordinator().cancel(id, "test complete"));
        });
        ASSERT_TRUE(foreign->recomputeCoordinator().hasPendingWork());
        expectRefusal("pending recompute work");
    }
}

TEST_F(DocumentCollaborationServiceTest, labelRenamePreparedOperationPublishesReferenceEffects)
{
    auto* dependent = _document->addObject<FeatureTest>("Dependent");
    dependent->setExpression(ObjectIdentifier::parse(dependent, "Float"),
                            Expression::parse(dependent, "<<Before>>.Float + 1"));
    _document->recompute();
    const auto wildcard = DocumentRevisionKey::unknownModelMutation();
    const auto revision = _document->collaborationRevisions().current(wildcard);
    auto prepared = prepare("rename-with-reference", "After");
    const auto result = _document->collaborationService().commitEdit(_session.sessionId(), prepared);
    ASSERT_TRUE(result.committed()) << result.message;
    EXPECT_GT(_document->collaborationRevisions().current(wildcard), revision);
    EXPECT_NE(dependent->getExpression(ObjectIdentifier::parse(dependent, "Float"))
                  .expression->toString().find("<<After>>"), std::string::npos);
}

namespace
{
class LabelGroupRegressionTest: public DocumentCollaborationServiceTest
{
protected:
    void SetUp() override
    {
        DocumentCollaborationServiceTest::SetUp();
        documents.push_back(_document);
        ASSERT_TRUE(_document->saveAs(("/tmp/" + _documentName + ".FCStd").c_str()));
        for (int i = 0; i < 2; ++i) {
            auto name = App::GetApplication().getUniqueDocumentName("LabelGroupDependent");
            auto* doc = App::GetApplication().newDocument(name.c_str());
            documents.push_back(doc);
            ASSERT_TRUE(doc->saveAs(("/tmp/" + name + ".FCStd").c_str()));
            auto* object = doc->addObject<FeatureTest>("Dependent");
            for (const char* prop : {"Float", "Integer"}) {
                object->setExpression(ObjectIdentifier::parse(object, prop),
                    Expression::parse(object, _documentName + "#<<Before>>.Float + 1"));
            }
            doc->recompute();
        }
        for (auto* doc : documents) {
            undos.push_back(doc->getAvailableUndos());
            redos.push_back(doc->getAvailableRedos());
            revisions.push_back(doc->collaborationRevisions().current(
                DocumentRevisionKey::unknownModelMutation()));
            sequences.push_back(publicationSequence(*doc));
        }
    }
    void TearDown() override
    {
        Internal::LabelReferenceUpdatesTestAccess::finalization(nullptr);
        Internal::LabelReferenceUpdatesTestAccess::rewrite(nullptr);
        Internal::LabelReferenceUpdatesTestAccess::historyMember(nullptr);
        auto& app = App::GetApplication();
        for (std::size_t i = 1; i < documents.size(); ++i) {
            const std::string name = documents[i]->getName();
            EXPECT_TRUE(app.closeDocument(name.c_str())) << "Failed to close dependent " << name;
        }
        DocumentCollaborationServiceTest::TearDown();
        EXPECT_EQ(app.getDocument(_documentName.c_str()), nullptr)
            << "Failed to close source " << _documentName;
    }
    void expectModel(const char* label)
    {
        EXPECT_EQ(_target->Label.getStrValue(), label);
        for (std::size_t i = 1; i < documents.size(); ++i) {
            auto* object = documents[i]->getObject("Dependent");
            for (const char* prop : {"Float", "Integer"}) {
                EXPECT_NE(object->getExpression(ObjectIdentifier::parse(object, prop))
                              .expression->toString().find(std::string("<<") + label + ">>"),
                          std::string::npos);
            }
        }
    }
    static DocumentPublicationSequence publicationSequence(Document& doc)
    {
        const auto identity = doc.collaborationRevisions().documentIdentity().value();
        return doc.collaborationRevisions().pollPublications(
            {identity.documentInstanceId, identity.lifecycleEpoch, 0}, 0).latestSequence;
    }
    void expectUnchanged()
    {
        expectModel("Before");
        for (std::size_t i = 0; i < documents.size(); ++i) {
            EXPECT_EQ(documents[i]->getAvailableUndos(), undos[i]);
            EXPECT_EQ(documents[i]->getAvailableRedos(), redos[i]);
            EXPECT_EQ(publicationSequence(*documents[i]), sequences[i]);
            EXPECT_EQ(documents[i]->collaborationRevisions().current(
                DocumentRevisionKey::unknownModelMutation()), revisions[i]);
        }
    }
    std::vector<Document*> documents;
    std::vector<unsigned int> undos, redos;
    std::vector<DocumentRevision> revisions;
    std::vector<DocumentPublicationSequence> sequences;
};

#if defined(FREECAD_DOCUMENTFILEWRITER_TEST_API)
Document* observedHistoryPeer = nullptr;
std::shared_ptr<Internal::CollaborationServiceLifetimeGate> observedHistoryGate;
int observedReplay = 0;
int unpinnedReplay = 0;
int observedAdmission = 0;
int unpinnedAdmission = 0;
int observedClear = 0;
int unpinnedClear = 0;
std::size_t retiredRedoDeletes = 0;
std::size_t targetRedoDeletes = 0;
int targetRedoId = 0;
Document* observedFinalizationDocument = nullptr;
bool sawFinalization = false;
std::size_t targetDeletesAtFinalization = 0;

void observeRetiredRedoDelete(int id) noexcept
{
    ++retiredRedoDeletes;
    if (id == targetRedoId) { ++targetRedoDeletes; }
}

void observeRedoFinalization(Document& document)
{
    if (&document == observedFinalizationDocument) {
        sawFinalization = true;
        targetDeletesAtFinalization = targetRedoDeletes;
    }
}

void observeHistoryMember(Document* peer, const char* stage)
{
    if (peer != observedHistoryPeer) { return; }
    std::lock_guard lock(observedHistoryGate->mutex);
    const auto owner = observedHistoryGate->accessOwners.find(std::this_thread::get_id());
    const bool pinned = owner != observedHistoryGate->accessOwners.end() && owner->second > 0;
    const std::string_view point(stage);
    if (point == "replay") { ++observedReplay; if (!pinned) { ++unpinnedReplay; } }
    if (point == "admit") { ++observedAdmission; if (!pinned) { ++unpinnedAdmission; } }
    if (point == "clear") { ++observedClear; if (!pinned) { ++unpinnedClear; } }
}

std::string closeProbeName;
Document* closeProbePeer = nullptr;
int closeProbeReplayCalls = 0;
bool closeProbeReentrantResult = true;
bool closeProbeForeignResult = true;

void probeCloseDuringReplay(Document* peer, const char* stage)
{
    if (peer != closeProbePeer || std::string_view(stage) != "replay") { return; }
    if (++closeProbeReplayCalls != 1) { return; }
    // Same-thread reentrant close owns the peer's lifetime admission: it must
    // be refused instead of draining its own pin and deadlocking.
    closeProbeReentrantResult = App::GetApplication().closeDocument(closeProbeName.c_str());
    // A foreign close must also be refused: the replay holds the peer's
    // serialization lock, so the close cannot claim the document.
    std::thread foreign([&] {
        closeProbeForeignResult = App::GetApplication().closeDocument(closeProbeName.c_str());
    });
    foreign.join();
}
#endif
}

#if defined(FREECAD_DOCUMENTFILEWRITER_TEST_API)
TEST_F(LabelGroupRegressionTest, redoRetirementWaitsForPreparedContextDestruction)
{
    ASSERT_TRUE(_document->collaborationService().commitCompatibilityMutation(
        {}, [&] { _target->Label.setValue("After"); }).committed());
    ASSERT_TRUE(_document->undo());
    expectModel("Before");
    const int groupedRedoId = _document->getTransactionID(false);
    ASSERT_GT(groupedRedoId, 0);
    for (auto* doc : documents) {
        ASSERT_GT(doc->getAvailableRedos(groupedRedoId), 0);
        ASSERT_EQ(doc->getTransactionID(false), groupedRedoId);
    }

    struct ResetHook
    {
        ~ResetHook()
        {
            Internal::setRetiredRedoDeleteHookForTesting(nullptr);
            Internal::LabelReferenceUpdatesTestAccess::finalization(nullptr);
            observedFinalizationDocument = nullptr;
        }
    } resetHook;
    retiredRedoDeletes = 0;
    targetRedoDeletes = 0;
    targetRedoId = groupedRedoId;
    observedFinalizationDocument = _document;
    sawFinalization = false;
    targetDeletesAtFinalization = 0;
    Internal::setRetiredRedoDeleteHookForTesting(&observeRetiredRedoDelete);
    Internal::LabelReferenceUpdatesTestAccess::finalization(&observeRedoFinalization);
    bool callbackRan = false;
    auto* target = static_cast<FeatureTest*>(_target);
    const auto result = _document->collaborationService().commitCompatibilityMutation(
        {}, [&] {
            callbackRan = true;
            // The coordinator owns an active prepared context here. Retire a
            // grouped redo through a peer while that context is still live.
            EXPECT_EQ(documents.back()->getTransactionID(false), groupedRedoId);
            EXPECT_GT(documents.back()->getAvailableRedos(groupedRedoId), 0);
            Internal::PreparedLabelReferenceUpdates::invalidateRedos(*documents.back());
            for (auto* doc : documents) { EXPECT_EQ(doc->getAvailableRedos(), 0); }
            EXPECT_EQ(retiredRedoDeletes, 0);
            target->String.setValue("New branch");
        });
    ASSERT_TRUE(callbackRan);
    ASSERT_TRUE(result.committed()) << result.message;
    EXPECT_TRUE(sawFinalization);
    EXPECT_EQ(targetDeletesAtFinalization, 0);
    EXPECT_EQ(targetRedoDeletes, documents.size());
    expectModel("Before");
    EXPECT_EQ(target->String.getStrValue(), "New branch");
    for (auto* doc : documents) { EXPECT_EQ(doc->getAvailableRedos(), 0); }
}

TEST_F(LabelGroupRegressionTest, foreignHistoryMemberIsPinnedBeforeUse)
{
    ASSERT_TRUE(_document->collaborationService().commitCompatibilityMutation(
        {}, [&] { _target->Label.setValue("After"); }).committed());
    observedHistoryPeer = documents.back();
    observedHistoryGate = Internal::DocumentCollaborationServiceTestAccess::lifetimeGate(
        observedHistoryPeer->collaborationService());
    ASSERT_TRUE(observedHistoryGate);
    observedReplay = unpinnedReplay = observedAdmission = unpinnedAdmission = 0;
    observedClear = unpinnedClear = 0;
    Internal::LabelReferenceUpdatesTestAccess::historyMember(&observeHistoryMember);

    ASSERT_TRUE(_document->undo());
    expectModel("Before");
    for (auto* doc : documents) { EXPECT_GT(doc->getAvailableRedos(), 0); }
    auto* target = static_cast<FeatureTest*>(_target);
    const auto result = _document->collaborationService().commitCompatibilityMutation(
        {}, [&] { target->String.setValue("New branch"); });
    ASSERT_TRUE(result.committed()) << result.message;
    expectModel("Before");
    EXPECT_EQ(target->String.getStrValue(), "New branch");
    for (auto* doc : documents) { EXPECT_EQ(doc->getAvailableRedos(), 0); }

    Internal::LabelReferenceUpdatesTestAccess::historyMember(nullptr);
    EXPECT_GT(observedReplay, 0);
    EXPECT_EQ(unpinnedReplay, 0) << "replay read the peer before lifecycle admission";
    EXPECT_GT(observedAdmission, 0);
    EXPECT_EQ(unpinnedAdmission, 0) << "redo admission read the peer before lifecycle admission";
    EXPECT_GT(observedClear, 0);
    EXPECT_EQ(unpinnedClear, 0) << "redo cleanup reached an unpinned peer";
    observedHistoryPeer = nullptr;
    observedHistoryGate.reset();
}

TEST_F(LabelGroupRegressionTest, groupedReplayAdmissionRefusesReentrantAndForeignClose)
{
    ASSERT_TRUE(_document->collaborationService().commitCompatibilityMutation(
        {}, [&] { _target->Label.setValue("After"); }).committed());
    closeProbePeer = documents.back();
    closeProbeName = closeProbePeer->getName();
    closeProbeReplayCalls = 0;
    closeProbeReentrantResult = true;
    closeProbeForeignResult = true;
    Internal::LabelReferenceUpdatesTestAccess::historyMember(&probeCloseDuringReplay);

    ASSERT_TRUE(_document->undo());
    Internal::LabelReferenceUpdatesTestAccess::historyMember(nullptr);

    expectModel("Before");
    EXPECT_EQ(closeProbeReplayCalls, 1)
        << "the peer admission boundary must be observed exactly once";
    EXPECT_FALSE(closeProbeReentrantResult)
        << "same-thread close must be refused while its lifetime admission is held";
    EXPECT_FALSE(closeProbeForeignResult)
        << "foreign close must be refused while the peer commit lock is held by replay";
    for (auto* doc : documents) { EXPECT_GT(doc->getAvailableRedos(), 0); }
    // The refused close did not touch or destroy the admitted peer.
    EXPECT_STREQ(closeProbePeer->getName(), closeProbeName.c_str());
    closeProbePeer = nullptr;
}

TEST_F(LabelGroupRegressionTest, closedPeerMakesSurvivingGroupedReplayRefuse)
{
    ASSERT_TRUE(_document->collaborationService().commitCompatibilityMutation(
        {}, [&] { _target->Label.setValue("After"); }).committed());
    ASSERT_TRUE(_document->undo());
    expectModel("Before");
    for (auto* doc : documents) { EXPECT_GT(doc->getAvailableRedos(), 0); }

    auto* peer = documents.back();
    const std::string peerName = peer->getName();
    ASSERT_TRUE(App::GetApplication().closeDocument(peerName.c_str()));
    documents.pop_back();

    // The surviving redo still names the closed member. Replay must refuse
    // before any model or history change instead of touching the stale entry.
    EXPECT_THROW(_document->redo(), Base::RuntimeError);
    expectModel("Before");
    for (auto* doc : documents) { EXPECT_GT(doc->getAvailableRedos(), 0); }

    // Ordinary branch semantics: a new native edit still commits and retires
    // the incomplete branch on every surviving document.
    auto* target = static_cast<FeatureTest*>(_target);
    const auto result = _document->collaborationService().commitCompatibilityMutation(
        {}, [&] { target->String.setValue("New branch"); });
    ASSERT_TRUE(result.committed()) << result.message;
    expectModel("Before");
    EXPECT_EQ(target->String.getStrValue(), "New branch");
    for (auto* doc : documents) { EXPECT_EQ(doc->getAvailableRedos(), 0); }
}

TEST_F(LabelGroupRegressionTest, busyForeignHistoryMemberRefusesBranchWithoutMutation)
{
    ASSERT_TRUE(_document->collaborationService().commitCompatibilityMutation(
        {}, [&] { _target->Label.setValue("After"); }).committed());
    ASSERT_TRUE(_document->undo());
    expectModel("Before");
    auto* peer = documents.back();

    std::mutex gateMutex;
    std::condition_variable gateChanged;
    bool peerLocked = false;
    bool releasePeer = false;
    std::thread holder([&] {
        std::unique_lock peerLock(
            Internal::DocumentCollaborationConcurrencyTestAccess::commitMutex(*peer));
        {
            std::lock_guard lock(gateMutex);
            peerLocked = true;
        }
        gateChanged.notify_all();
        std::unique_lock lock(gateMutex);
        gateChanged.wait(lock, [&] { return releasePeer; });
    });
    {
        std::unique_lock lock(gateMutex);
        const bool locked = gateChanged.wait_for(
            lock,
            tests::scaledTimeout(std::chrono::seconds(2)),
            [&] { return peerLocked; });
        ASSERT_TRUE(locked);
    }

    auto* target = static_cast<FeatureTest*>(_target);
    const auto result = _document->collaborationService().commitCompatibilityMutation(
        {}, [&] { target->String.setValue("Refused branch"); });

    {
        std::lock_guard lock(gateMutex);
        releasePeer = true;
    }
    gateChanged.notify_all();
    holder.join();

    EXPECT_FALSE(result.committed())
        << "a busy foreign history member must refuse the branch before mutation";
    expectModel("Before");
    EXPECT_NE(target->String.getStrValue(), "Refused branch");
    for (auto* doc : documents) { EXPECT_GT(doc->getAvailableRedos(), 0); }
}

TEST_F(LabelGroupRegressionTest, sealedSourceRetiresOnlyItsOwnRedos)
{
    ASSERT_TRUE(_document->collaborationService().commitCompatibilityMutation(
        {}, [&] { _target->Label.setValue("After"); }).committed());
    ASSERT_TRUE(_document->undo());
    expectModel("Before");
    auto* sealed = documents.back();
    const auto sealedRedos = sealed->getAvailableRedos();
    ASSERT_GT(sealedRedos, 0);
    auto gate = Internal::DocumentCollaborationServiceTestAccess::lifetimeGate(
        sealed->collaborationService());
    ASSERT_TRUE(gate);
    {
        std::lock_guard lock(gate->mutex);
        gate->sealed = true;
    }
    EXPECT_FALSE(Internal::DocumentCollaborationServiceTestAccess::pinDocumentAccess(
        sealed->collaborationService()));

    const auto sourceRedos = _document->getAvailableRedos();
    const auto peerRedos = documents[1]->getAvailableRedos();
    Internal::PreparedLabelReferenceUpdates::invalidateRedos(*sealed);

    EXPECT_EQ(sealed->getAvailableRedos(), 0)
        << "a sealed source retires its own redo without admitting a peer";
    EXPECT_EQ(_document->getAvailableRedos(), sourceRedos)
        << "a sealed source must not touch another document's redo branch";
    EXPECT_EQ(documents[1]->getAvailableRedos(), peerRedos);
    {
        std::lock_guard lock(gate->mutex);
        gate->sealed = false;
        gate->changed.notify_all();
    }
}

TEST_F(LabelGroupRegressionTest, sealedMemberIsSkippedByRedoAdmission)
{
    ASSERT_TRUE(_document->collaborationService().commitCompatibilityMutation(
        {}, [&] { _target->Label.setValue("After"); }).committed());
    ASSERT_TRUE(_document->undo());
    expectModel("Before");
    auto* sealed = documents.back();
    const auto sealedRedos = sealed->getAvailableRedos();
    ASSERT_GT(sealedRedos, 0);
    auto gate = Internal::DocumentCollaborationServiceTestAccess::lifetimeGate(
        sealed->collaborationService());
    ASSERT_TRUE(gate);
    {
        std::lock_guard lock(gate->mutex);
        gate->sealed = true;
    }

    Internal::PreparedLabelReferenceUpdates::invalidateRedos(*_document);
    EXPECT_EQ(_document->getAvailableRedos(), 0);
    EXPECT_EQ(sealed->getAvailableRedos(), sealedRedos)
        << "a sealed group member must be skipped, not admitted";
    EXPECT_EQ(documents[1]->getAvailableRedos(), 0)
        << "an admitted surviving member still retires its redo branch";
    {
        std::lock_guard lock(gate->mutex);
        gate->sealed = false;
        gate->changed.notify_all();
    }
}

TEST_F(LabelGroupRegressionTest, pendingForeignTransactionRefusesBranch)
{
    ASSERT_TRUE(_document->collaborationService().commitCompatibilityMutation(
        {}, [&] { _target->Label.setValue("After"); }).committed());
    ASSERT_TRUE(_document->undo());
    expectModel("Before");
    auto* peer = documents.back();
    ASSERT_GT(Internal::DocumentCollaborationConcurrencyTestAccess::
                  openTransactionPreservingRedo(*peer, "peer pending"),
              0);

    auto* target = static_cast<FeatureTest*>(_target);
    const auto result = _document->collaborationService().commitCompatibilityMutation(
        {}, [&] { target->String.setValue("Refused branch"); });
    peer->abortTransaction();

    EXPECT_FALSE(result.committed())
        << "a member with a pending transaction must refuse the branch";
    expectModel("Before");
    EXPECT_NE(target->String.getStrValue(), "Refused branch");
    for (auto* doc : documents) { EXPECT_GT(doc->getAvailableRedos(), 0); }
}

TEST_F(LabelGroupRegressionTest, blockedForeignMutationRefusesBranch)
{
    ASSERT_TRUE(_document->collaborationService().commitCompatibilityMutation(
        {}, [&] { _target->Label.setValue("After"); }).committed());
    ASSERT_TRUE(_document->undo());
    expectModel("Before");
    auto* peer = documents.back();
    Internal::DocumentCollaborationConcurrencyTestAccess::beginStableRead(*peer);

    auto* target = static_cast<FeatureTest*>(_target);
    const auto result = _document->collaborationService().commitCompatibilityMutation(
        {}, [&] { target->String.setValue("Refused branch"); });
    Internal::DocumentCollaborationConcurrencyTestAccess::finishStableRead(*peer);

    EXPECT_FALSE(result.committed())
        << "a member in a lifecycle mutation block must refuse the branch";
    expectModel("Before");
    EXPECT_NE(target->String.getStrValue(), "Refused branch");
    for (auto* doc : documents) { EXPECT_GT(doc->getAvailableRedos(), 0); }
}

TEST_F(LabelGroupRegressionTest, closingParticipantIsRefusedDuringReplay)
{
    ASSERT_TRUE(_document->collaborationService().commitCompatibilityMutation(
        {}, [&] { _target->Label.setValue("After"); }).committed());
    expectModel("After");
    auto* peer = documents[1];
    auto gate = Internal::DocumentCollaborationServiceTestAccess::lifetimeGate(
        peer->collaborationService());
    ASSERT_TRUE(gate);
    {
        std::lock_guard lock(gate->mutex);
        gate->sealed = true;
    }
    EXPECT_THROW(_document->undo(), Base::RuntimeError);
    {
        std::lock_guard lock(gate->mutex);
        gate->sealed = false;
        gate->changed.notify_all();
    }
    expectModel("After");
    for (auto* doc : documents) { EXPECT_EQ(doc->getAvailableRedos(), 0); }
}

TEST_F(LabelGroupRegressionTest, busyParticipantIsRefusedDuringReplay)
{
    ASSERT_TRUE(_document->collaborationService().commitCompatibilityMutation(
        {}, [&] { _target->Label.setValue("After"); }).committed());
    expectModel("After");
    auto* peer = documents[1];

    std::mutex gateMutex;
    std::condition_variable gateChanged;
    bool peerLocked = false;
    bool releasePeer = false;
    std::thread holder([&] {
        std::unique_lock peerLock(
            Internal::DocumentCollaborationConcurrencyTestAccess::commitMutex(*peer));
        {
            std::lock_guard lock(gateMutex);
            peerLocked = true;
        }
        gateChanged.notify_all();
        std::unique_lock lock(gateMutex);
        gateChanged.wait(lock, [&] { return releasePeer; });
    });
    {
        std::unique_lock lock(gateMutex);
        const bool locked = gateChanged.wait_for(
            lock,
            tests::scaledTimeout(std::chrono::seconds(2)),
            [&] { return peerLocked; });
        ASSERT_TRUE(locked);
    }
    EXPECT_THROW(_document->undo(), Base::RuntimeError);
    {
        std::lock_guard lock(gateMutex);
        releasePeer = true;
    }
    gateChanged.notify_all();
    holder.join();

    expectModel("After");
    for (auto* doc : documents) { EXPECT_EQ(doc->getAvailableRedos(), 0); }
}
#endif

TEST_F(LabelGroupRegressionTest, crossDocumentRenameUndoRedoRestoresEveryHistory)
{
    const auto result = _document->collaborationService().commitCompatibilityMutation(
        {}, [&] { _target->Label.setValue("After"); });
    ASSERT_TRUE(result.committed()) << result.message;
    expectModel("After");
    for (std::size_t i = 0; i < documents.size(); ++i) {
        EXPECT_EQ(documents[i]->getAvailableUndos(), undos[i] + 1);
    }
    ASSERT_TRUE(_document->undo());
    expectModel("Before");
    for (std::size_t i = 0; i < documents.size(); ++i) {
        EXPECT_EQ(documents[i]->getAvailableUndos(), undos[i]);
        EXPECT_EQ(documents[i]->getAvailableRedos(), redos[i] + 1);
    }
    // Start redo at a dependent: either end must find the whole group.
    ASSERT_GT(documents.back()->getAvailableRedos(), 0);
    ASSERT_TRUE(documents.back()->redo());
    expectModel("After");
    for (std::size_t i = 0; i < documents.size(); ++i) {
        EXPECT_EQ(documents[i]->getAvailableUndos(), undos[i] + 1);
        EXPECT_EQ(documents[i]->getAvailableRedos(), redos[i]);
    }
}

// Round 27: the source's own expression also participates in Label replay.
TEST_F(LabelGroupRegressionTest, localAndExternalReferencesRedoFromSource)
{
    auto* local = _document->addObject<FeatureTest>("LocalDependent");
    local->setExpression(ObjectIdentifier::parse(local, "Float"),
                         Expression::parse(local, "<<Before>>.Float + 1"));
    _document->recompute();
    const auto result = _document->collaborationService().commitCompatibilityMutation(
        {}, [&] { _target->Label.setValue("After"); });
    ASSERT_TRUE(result.committed()) << result.message;
    for (int cycle = 0; cycle < 2; ++cycle) {
        expectModel("After");
        EXPECT_NE(local->getExpression(ObjectIdentifier::parse(local, "Float"))
                      .expression->toString().find("<<After>>"), std::string::npos);
        ASSERT_TRUE(_document->undo());
        expectModel("Before");
        EXPECT_NE(local->getExpression(ObjectIdentifier::parse(local, "Float"))
                      .expression->toString().find("<<Before>>"), std::string::npos);
        for (std::size_t i = 0; i < documents.size(); ++i) {
            EXPECT_EQ(documents[i]->getAvailableUndos(), undos[i]);
            EXPECT_EQ(documents[i]->getAvailableRedos(), redos[i] + 1);
        }
        ASSERT_TRUE(_document->redo());
        expectModel("After");
        for (std::size_t i = 0; i < documents.size(); ++i) {
            EXPECT_EQ(documents[i]->getAvailableUndos(), undos[i] + 1);
            EXPECT_EQ(documents[i]->getAvailableRedos(), redos[i]);
        }
    }
}

TEST_F(DocumentCollaborationServiceTest, labelRedoWithSourceBeforeDependent)
{
    const auto name = App::GetApplication().getUniqueDocumentName("zzzLabelDependent");
    auto* foreign = App::GetApplication().newDocument(name.c_str());
    auto close = Base::ScopeGuard([&] { App::GetApplication().closeDocument(name.c_str()); });
    auto* dependent = foreign->addObject<FeatureTest>("Dependent");
    auto* local = _document->addObject<FeatureTest>("LocalDependent");
    _target->Label.setValue("Target");
    ASSERT_TRUE(_document->saveAs(("/tmp/" + _documentName + ".FCStd").c_str()));
    ASSERT_TRUE(foreign->saveAs(("/tmp/" + name + ".FCStd").c_str()));
    dependent->setExpression(ObjectIdentifier::parse(dependent, "Float"),
        Expression::parse(dependent, _documentName + "#<<Target>>.Float + 1"));
    local->setExpression(ObjectIdentifier::parse(local, "Float"),
        Expression::parse(local, "<<Target>>.Float + 1"));
    _document->recompute();
    foreign->recompute();
    const auto sourceUndos = _document->getAvailableUndos();
    const auto foreignUndos = foreign->getAvailableUndos();
    const auto result = _document->collaborationService().commitCompatibilityMutation(
        {}, [&] { _target->Label.setValue("After"); });
    ASSERT_TRUE(result.committed()) << result.message;
    ASSERT_TRUE(_document->undo());
    EXPECT_NE(dependent->getExpression(ObjectIdentifier::parse(dependent, "Float"))
                  .expression->toString().find("<<Target>>"), std::string::npos);
    EXPECT_EQ(foreign->getAvailableUndos(), foreignUndos);
    ASSERT_TRUE(_document->redo());
    EXPECT_EQ(_target->Label.getStrValue(), "After");
    EXPECT_NE(local->getExpression(ObjectIdentifier::parse(local, "Float"))
                  .expression->toString().find("<<After>>"), std::string::npos);
    EXPECT_NE(dependent->getExpression(ObjectIdentifier::parse(dependent, "Float"))
                  .expression->toString().find("<<After>>"), std::string::npos);
    EXPECT_EQ(_document->getAvailableUndos(), sourceUndos + 1);
    EXPECT_EQ(foreign->getAvailableUndos(), foreignUndos + 1);
    EXPECT_EQ(_document->getAvailableRedos(), 0);
    EXPECT_EQ(foreign->getAvailableRedos(), 0);
}

TEST_F(LabelGroupRegressionTest, readOnlyCompatibilityCommitPreservesGroupedRedo)
{
    const auto renamed = _document->collaborationService().commitCompatibilityMutation(
        {}, [&] { _target->Label.setValue("After"); });
    ASSERT_TRUE(renamed.committed()) << renamed.message;
    ASSERT_TRUE(_document->undo());
    const auto inspected = documents.back()->collaborationService().commitCompatibilityMutation(
        {}, [&] {
            EXPECT_EQ(_target->Label.getStrValue(), "Before");
            EXPECT_GT(documents.back()->getAvailableUndos(), 0);
        });
    ASSERT_TRUE(inspected.committed()) << inspected.message;
    for (std::size_t i = 0; i < documents.size(); ++i) {
        EXPECT_EQ(documents[i]->getAvailableUndos(), undos[i]);
        EXPECT_EQ(documents[i]->getAvailableRedos(), redos[i] + 1);
    }
    ASSERT_TRUE(_document->redo());
    expectModel("After");
    for (std::size_t i = 0; i < documents.size(); ++i) {
        EXPECT_EQ(documents[i]->getAvailableUndos(), undos[i] + 1);
        EXPECT_EQ(documents[i]->getAvailableRedos(), redos[i]);
    }
}

// Review regressions: branching must retire the complete Label history group.
class LabelBranchRegressionTest: public LabelGroupRegressionTest,
                                public ::testing::WithParamInterface<bool>
{};

TEST_P(LabelBranchRegressionTest, atomicPresentationBranchInvalidatesEveryRedo)
{
    ASSERT_TRUE(_document->collaborationService().commitCompatibilityMutation(
        {}, [&] { _target->Label.setValue("After"); }).committed());
    ASSERT_TRUE(_document->undo());
    auto* branch = GetParam() ? documents.back() : _document;
    auto* object = static_cast<FeatureTest*>(branch->getObject(
        GetParam() ? "Dependent" : "Target"));
    auto& service = branch->collaborationService();
    const bool before = object->Visibility.getValue();
    const std::vector<CollaborationAtomicPresentationWrite> allowedWrites {
        {branch->collaborationObjectIdentity(*object), "Visibility"}};
    std::optional<CollaborationAtomicCommitPointResult> commit;
    const auto result = Internal::DocumentCollaborationServiceTestAccess::serializeAtomic(
        service, [&] {
            object->Visibility.setValue(!before);
            commit.emplace(Internal::DocumentCollaborationServiceTestAccess::commitAtomic(service));
        }, allowedWrites);
    ASSERT_TRUE(result.committed()) << result.message;
    ASSERT_TRUE(commit.has_value());
    ASSERT_TRUE(commit->committed) << commit->diagnostic;
    for (auto* doc : documents) {
        EXPECT_EQ(doc->getAvailableRedos(), 0u);
        EXPECT_FALSE(doc->redo());
    }
    expectModel("Before");
}

TEST_P(LabelBranchRegressionTest, realBranchInvalidatesEveryRedo)
{
    ASSERT_TRUE(_document->collaborationService().commitCompatibilityMutation(
        {}, [&] { _target->Label.setValue("After"); }).committed());
    ASSERT_TRUE(_document->undo());
    auto* branch = GetParam() ? documents.back() : _document;
    auto* object = static_cast<FeatureTest*>(branch->getObject(
        GetParam() ? "Dependent" : "Target"));
    ASSERT_TRUE(branch->collaborationService().commitCompatibilityMutation(
        {}, [&] { object->String.setValue("New branch"); }).committed());
    for (auto* doc : documents) {
        EXPECT_EQ(doc->getAvailableRedos(), 0u);
        EXPECT_FALSE(doc->redo());
    }
    expectModel("Before");
}

TEST_P(LabelBranchRegressionTest, missingMemberRefusesReplayBeforeAnyMutation)
{
    ASSERT_TRUE(_document->collaborationService().commitCompatibilityMutation(
        {}, [&] { _target->Label.setValue("After"); }).committed());
    if (GetParam()) {
        ASSERT_TRUE(_document->undo());
    }
    documents.back()->clearUndos();
    // Explicit transaction IDs must enforce membership too.
    const int id = _document->getTransactionID(!GetParam());
    if (GetParam()) {
        // Clearing one member's redo invalidates the complete group.
        for (auto* doc : documents) { EXPECT_EQ(doc->getAvailableRedos(), 0u); }
        EXPECT_FALSE(_document->redo(id));
    }
    else {
        EXPECT_THROW(static_cast<void>(_document->undo(id)), Base::RuntimeError);
    }
    expectModel(GetParam() ? "Before" : "After");
}

TEST_P(LabelBranchRegressionTest, explicitRangeCannotSplitAnIntermediateGroup)
{
    auto* target = static_cast<FeatureTest*>(_target);
    ASSERT_TRUE(_document->collaborationService().commitCompatibilityMutation(
        {}, [&] { target->String.setValue("Before group"); }).committed());
    const int beforeId = _document->getTransactionID(true);
    for (auto* doc : documents) { doc->recompute(); }
    const auto renamed = _document->collaborationService().commitCompatibilityMutation(
        {}, [&] { _target->Label.setValue("After"); });
    ASSERT_TRUE(renamed.committed()) << renamed.message;
    ASSERT_TRUE(_document->collaborationService().commitCompatibilityMutation(
        {}, [&] { target->String.setValue("After group"); }).committed());
    const int afterId = _document->getTransactionID(true);
    for (auto* doc : documents) { doc->recompute(); }
    if (GetParam()) {
        ASSERT_TRUE(_document->undo());
        ASSERT_TRUE(_document->undo());
        ASSERT_TRUE(_document->undo());
        const auto before = target->String.getStrValue();
        EXPECT_THROW(static_cast<void>(_document->redo(afterId)), Base::RuntimeError);
        EXPECT_EQ(target->String.getStrValue(), before);
        expectModel("Before");
    }
    else {
        EXPECT_THROW(static_cast<void>(_document->undo(beforeId)), Base::RuntimeError);
        EXPECT_EQ(target->String.getStrValue(), "After group");
        expectModel("After");
    }
}

INSTANTIATE_TEST_SUITE_P(SourceAndDependent, LabelBranchRegressionTest, ::testing::Bool());

// Every category also runs against an ordinary single-document redo branch.
class RedoMutationRegressionTest: public LabelGroupRegressionTest,
    public ::testing::WithParamInterface<std::tuple<bool, int>>
{};

TEST_P(RedoMutationRegressionTest, changedCompatibilityCommitDiscardsRedo)
{
    const auto [grouped, kind] = GetParam();
    auto* doc = grouped ? documents.back() : _document;
    auto* object = static_cast<FeatureTest*>(doc->getObject(grouped ? "Dependent" : "Target"));
    ASSERT_TRUE(_document->collaborationService().commitCompatibilityMutation({}, [&] {
        if (grouped) { _target->Label.setValue("After"); }
        else { static_cast<FeatureTest*>(_target)->String.setValue("History"); }
    }).committed());
    ASSERT_TRUE(_document->undo());
    ASSERT_GT(doc->getAvailableRedos(), 0u);
    const auto changed = doc->collaborationService().commitCompatibilityMutationWithPolicy(
        {}, [&] {
            switch (kind) {
                case 0: doc->Comment.setValue("A real document edit"); break;
                case 1: doc->Label.setValue("A new document label"); break;
                case 2: object->touch(); break;
                case 3:
                    object->setExpression(ObjectIdentifier::parse(object, "Float"),
                                          Expression::parse(object, "42"));
                    break;
                case 4: {
                    // Solvers suppress property recompute while applying Placement.
                    Base::ObjectStatusLocker<Property::Status, Property> guard(
                        Property::NoRecompute, &object->Placement);
                    object->Placement.setValue(Base::Placement(Base::Vector3d(12, 0, 0),
                                                               Base::Rotation()));
                    break;
                }
            }
        }, CollaborationCompatibilityRecomputePolicy::Deferred);
    ASSERT_TRUE(changed.committed()) << changed.message;
    if (kind == 2) { EXPECT_TRUE(object->isTouched()); }
    for (auto* member : grouped ? documents : std::vector<Document*> {_document}) {
        EXPECT_EQ(member->getAvailableRedos(), 0u);
        EXPECT_FALSE(member->redo());
    }
    if (grouped && kind != 3) { expectModel("Before"); }
}

TEST_P(RedoMutationRegressionTest, nativeMutationRespectsGroupedRedoMembership)
{
    const auto [grouped, kind] = GetParam();
    auto* doc = grouped ? documents.back() : _document;
    auto* object = static_cast<FeatureTest*>(doc->getObject(grouped ? "Dependent" : "Target"));
    ASSERT_TRUE(_document->collaborationService().commitCompatibilityMutation({}, [&] {
        if (grouped) { _target->Label.setValue("After"); }
        else { static_cast<FeatureTest*>(_target)->String.setValue("History"); }
    }).committed());
    ASSERT_TRUE(_document->undo());
    ASSERT_GT(doc->getAvailableRedos(), 0u);
    {
        switch (kind) {
            case 0: doc->Comment.setValue("A real document edit"); break;
            case 1: doc->Label.setValue("A new document label"); break;
            case 2: object->touch(); break;
            case 3:
                object->setExpression(ObjectIdentifier::parse(object, "Float"),
                                      Expression::parse(object, "42"));
                break;
            case 4: {
                // Solvers suppress property recompute while applying Placement.
                Base::ObjectStatusLocker<Property::Status, Property> guard(
                    Property::NoRecompute, &object->Placement);
                object->Placement.setValue(Base::Placement(Base::Vector3d(12, 0, 0),
                                                           Base::Rotation()));
                break;
            }
        }
    }
    if (kind == 2) { EXPECT_TRUE(object->isTouched()); }
    if (grouped) {
        for (auto* member : documents) {
            EXPECT_EQ(member->getAvailableRedos(), 0u);
            EXPECT_FALSE(member->redo());
        }
    }
    else {
        // Legacy unbooked native edits leave ordinary history available. A
        // compatibility callback is the single-document commit boundary above.
        EXPECT_EQ(_document->getAvailableRedos(), 1u);
    }
    if (grouped && kind != 3) { expectModel("Before"); }
}

INSTANTIATE_TEST_SUITE_P(SingleAndGrouped, RedoMutationRegressionTest,
    ::testing::Combine(::testing::Bool(), ::testing::Range(0, 5)));

// Failed callbacks can leave non-transactional document metadata changed.
// Such a boundary is not an unchanged rollback and cannot keep its old redo.
class FailedMetadataRedoRegressionTest: public LabelGroupRegressionTest,
    public ::testing::WithParamInterface<std::tuple<bool, bool>>
{};

TEST_P(FailedMetadataRedoRegressionTest, unrestoredDocumentMetadataDiscardsRedo)
{
    const auto [grouped, label] = GetParam();
    auto* doc = grouped ? documents.back() : _document;
    ASSERT_TRUE(_document->collaborationService().commitCompatibilityMutation({}, [&] {
        if (grouped) { _target->Label.setValue("After"); }
        else { static_cast<FeatureTest*>(_target)->String.setValue("History"); }
    }).committed());
    ASSERT_TRUE(_document->undo());
    auto& property = label ? doc->Label : doc->Comment;
    const auto result = doc->collaborationService().commitCompatibilityMutation({}, [&] {
        property.setValue("Metadata changed before failure");
        throw std::runtime_error("after document metadata change");
    });
    ASSERT_FALSE(result.committed());
    ASSERT_EQ(property.getStrValue(), "Metadata changed before failure");
    for (auto* member : grouped ? documents : std::vector<Document*> {_document}) {
        EXPECT_EQ(member->getAvailableRedos(), 0u);
        EXPECT_FALSE(member->redo());
    }
    if (grouped) { expectModel("Before"); }
}

INSTANTIATE_TEST_SUITE_P(SingleAndGrouped, FailedMetadataRedoRegressionTest,
    ::testing::Combine(::testing::Bool(), ::testing::Bool()));

TEST_F(LabelGroupRegressionTest, caughtAdmissionFailureCannotCommitHalfRename)
{
    documents.back()->openTransaction("Busy dependent");
    documents.back()->getObject("Dependent")->Label.setValue("Busy");
    // The pending user edit is the boundary this failed rename must preserve.
    undos.back() = documents.back()->getAvailableUndos();
    sequences.back() = publicationSequence(*documents.back());
    bool caught = false;
    const auto result = _document->collaborationService().commitCompatibilityMutation(
        {}, [&] {
            try { _target->Label.setValue("After"); }
            catch (...) { caught = true; }
            EXPECT_EQ(_target->Label.getStrValue(), "Before");
        });
    EXPECT_TRUE(caught);
    EXPECT_FALSE(result.committed());
    expectUnchanged();
    documents.back()->abortTransaction();
}

TEST_F(LabelGroupRegressionTest, caughtRewriteFailureForcesGroupRollback)
{
    Internal::LabelReferenceUpdatesTestAccess::rewrite([] { throw std::runtime_error("rewrite injection"); });
    bool caught = false;
    const auto result = _document->collaborationService().commitCompatibilityMutation(
        {}, [&] {
            try { _target->Label.setValue("After"); }
            catch (...) { caught = true; }
        });
    EXPECT_TRUE(caught);
    EXPECT_FALSE(result.committed());
    expectUnchanged();
}

TEST_F(LabelGroupRegressionTest, finalizationFailureRestoresAllParticipants)
{
    Internal::LabelReferenceUpdatesTestAccess::finalization([](Document& doc) {
        if (std::string(doc.getName()).find("LabelGroupDependent") == 0) {
            throw std::runtime_error("finalization injection");
        }
    });
    try {
        const auto result = _document->collaborationService().commitCompatibilityMutation(
            {}, [&] { _target->Label.setValue("After"); });
        EXPECT_FALSE(result.committed());
    }
    catch (...) {} // Baseline throws after the source transaction has been consumed.
    Internal::LabelReferenceUpdatesTestAccess::finalization(nullptr);
    expectUnchanged();
}

TEST_F(LabelGroupRegressionTest, poisonedDependentRejectedBeforeAnyMutation)
{
    Internal::DocumentStructuralCompatibilityTestAccess::onPoisonedDocument(*documents.back());
    const auto result = _document->collaborationService().commitCompatibilityMutation(
        {}, [&] { _target->Label.setValue("After"); });
    EXPECT_FALSE(result.committed());
    expectUnchanged();
}

TEST_F(LabelGroupRegressionTest, poisonedDependentPreservesExistingRedoBranches)
{
    for (std::size_t i = 0; i < documents.size(); ++i) {
        auto* doc = documents[i];
        auto* object = i == 0 ? _target : doc->getObject("Dependent");
        doc->openTransaction("Existing redo branch");
        static_cast<FeatureTest*>(object)->String.setValue("Existing redo value");
        doc->commitTransaction();
        ASSERT_TRUE(doc->undo());
        doc->recompute();
        undos[i] = doc->getAvailableUndos();
        redos[i] = doc->getAvailableRedos();
        ASSERT_GT(redos[i], 0u);
        revisions[i] = doc->collaborationRevisions().current(
            DocumentRevisionKey::unknownModelMutation());
        sequences[i] = publicationSequence(*doc);
    }
    Internal::DocumentStructuralCompatibilityTestAccess::onPoisonedDocument(*documents.back());
    const auto result = _document->collaborationService().commitCompatibilityMutation(
        {}, [&] { _target->Label.setValue("After"); });
    EXPECT_FALSE(result.committed());
    expectUnchanged();
}

TEST_F(DocumentCollaborationServiceTest, failedStabilizationRestoresOwnErrorSnapshot)
{
    auto* pending = _document->addObject<App::FeatureTest>("Pending");
    auto* existing = _document->addObject<App::FeatureTest>("ExistingError");
    existing->ExceptionType.setValue(1);
    _document->recompute();
    existing->purgeTouched();
    const std::string originalError = _document->getErrorDescription(existing);
    const auto originalStatus = existing->getStatus();
    pending->ExceptionType.setValue(1);
    const auto pendingStatus = pending->getStatus();
    const auto undos = _document->getAvailableUndos();
    for (int attempt = 0; attempt < 2; ++attempt) {
        const auto result = App::Internal::DocumentStructuralCompatibilityTestAccess::failedStabilization(
            *_document, *pending, attempt == 1);
        EXPECT_TRUE(result.restored) << result.diagnostic.data();
        EXPECT_NE(std::string(result.diagnostic.data()).find("stabilization"), std::string::npos)
            << result.diagnostic.data();
        EXPECT_STREQ(_document->getErrorDescription(existing), originalError.c_str());
        EXPECT_EQ(existing->getStatus(), originalStatus);
        EXPECT_EQ(pending->getStatus(), pendingStatus);
        EXPECT_EQ(_document->getErrorDescription(pending), nullptr);
        EXPECT_STREQ(pending->Label.getValue(), "Pending");
        EXPECT_FALSE(_document->hasPendingTransaction());
        EXPECT_FALSE(_document->getMutationReadiness().poisoned);
        EXPECT_EQ(_document->getAvailableUndos(), undos);
    }
}


TEST_F(LabelGroupRegressionTest, nativeErrorSnapshotsSurviveGroupedRollbackAndReplay)
{
    std::vector<App::FeatureTest*> errors;
    std::vector<std::string> diagnostics;
    std::vector<unsigned long> statuses;
    for (auto* doc : documents) {
        auto* error = doc->addObject<App::FeatureTest>("ExistingError");
        error->ExceptionType.setValue(1);
        doc->recompute();
        error->purgeTouched();
        errors.push_back(error);
        diagnostics.emplace_back(doc->getErrorDescription(error));
        statuses.push_back(error->getStatus());
    }
    const auto expectErrors = [&] {
        for (std::size_t i = 0; i < documents.size(); ++i) {
            EXPECT_STREQ(documents[i]->getErrorDescription(errors[i]), diagnostics[i].c_str());
            EXPECT_EQ(errors[i]->getStatus(), statuses[i]);
            EXPECT_FALSE(documents[i]->getMutationReadiness().poisoned);
        }
    };
    const auto result = _document->collaborationService().commitCompatibilityMutation(
        {}, [&] { _target->Label.setValue("After"); });
    ASSERT_TRUE(result.committed()) << result.message;
    for (int cycle = 0; cycle < 2; ++cycle) {
        ASSERT_TRUE(_document->undo());
        expectModel("Before");
        expectErrors();
        ASSERT_TRUE(documents.back()->redo());
        expectModel("After");
        expectErrors();
    }
    const auto failed = _document->collaborationService().commitCompatibilityMutationWithPostcondition(
        {}, [&] { _target->Label.setValue("Rejected"); }, [] { return false; });
    EXPECT_FALSE(failed.committed());
    expectModel("After");
    expectErrors();
}

namespace
{

std::shared_ptr<Internal::CollaborationServiceLifetimeGate> documentLifetimeGate(Document& document)
{
    return Internal::DocumentCollaborationServiceTestAccess::lifetimeGate(
        document.collaborationService());
}

CollaborationRegistry& mutableCollaborationRegistry()
{
    return const_cast<CollaborationRegistry&>(GetApplication().collaborationRegistry());
}

CollaborationDeferredExternalRecompute deferredExternalRecord(
    Document& target,
    Document& source,
    DocumentObject& object,
    std::weak_ptr<Internal::RecomputeBacklinkTarget> token = {})
{
    CollaborationDeferredExternalRecompute record;
    record.document = target.collaborationIdentity();
    record.lifetimeGate = documentLifetimeGate(target);
    record.object = std::move(token);
    record.objectId = object.getID();
    if (const auto locked = record.object.lock()) {
        record.attachmentId = locked->attachmentId;
    }
    record.sourceDocument = source.collaborationIdentity();
    record.sourceLifetimeGate = documentLifetimeGate(source);
    return record;
}

class DeferredExternalRecomputeTest: public ::testing::Test
{
protected:
    static void SetUpTestSuite()
    {
        tests::initApplication();
    }

    void SetUp() override
    {
        _directory = std::filesystem::temp_directory_path()
            / ("fc-deferred-ext-recompute-"
               + std::to_string(
                   std::chrono::steady_clock::now().time_since_epoch().count()));
        std::filesystem::create_directories(_directory);

        _sourceName = GetApplication().getUniqueDocumentName("ExtRecomputeSource");
        _drivenName = GetApplication().getUniqueDocumentName("ExtRecomputeDriven");
        _source = GetApplication().newDocument(_sourceName.c_str(), "Source");
        _driven = GetApplication().newDocument(_drivenName.c_str(), "Driven");
        ASSERT_NE(_source, nullptr);
        ASSERT_NE(_driven, nullptr);
        ASSERT_NE(_source->executionLane(), nullptr);
        ASSERT_NE(_driven->executionLane(), nullptr);
        ASSERT_NE(_source->executionLane()->ownerThreadId(),
                  _driven->executionLane()->ownerThreadId());

        _sourceObject = _source->addObject<FeatureTest>("SourceObj");
        _drivenObject = _driven->addObject<FeatureTest>("DrivenObj");
        ASSERT_NE(_sourceObject, nullptr);
        ASSERT_NE(_drivenObject, nullptr);

        _sourceObject->Float.setValue(6.0);
        _drivenObject->Float.setValue(10.0);
        ASSERT_TRUE(_source->saveAs((_directory / "source.FCStd").string().c_str()));
        ASSERT_TRUE(_driven->saveAs((_directory / "driven.FCStd").string().c_str()));

        linkDrivenObject();
    }

    void linkDrivenObject()
    {
        const std::string expression =
            _sourceName + "#" + _sourceObject->getNameInDocument() + ".Float";
        _drivenObject->setExpression(
            ObjectIdentifier(_drivenObject->Float),
            std::shared_ptr<Expression>(Expression::parse(_drivenObject, expression)));
        static_cast<void>(_source->recompute());
        static_cast<void>(_driven->recompute());
        ASSERT_FALSE(_sourceObject->isTouched());
        ASSERT_FALSE(_drivenObject->isTouched());
        ASSERT_DOUBLE_EQ(_drivenObject->Float.getValue(), 6.0);
    }

    void settleSource(const std::function<void()>& afterSettle, bool commit = true)
    {
        Internal::DocumentStructuralCompatibilityTestAccess::settleWithBarrier(
            *_source, *_sourceObject, afterSettle, commit);
    }

    void TearDown() override
    {
        if (GetApplication().getDocument(_drivenName.c_str())) {
            GetApplication().closeDocument(_drivenName.c_str());
        }
        if (GetApplication().getDocument(_sourceName.c_str())) {
            GetApplication().closeDocument(_sourceName.c_str());
        }
        std::error_code error;
        std::filesystem::remove_all(_directory, error);
    }

    std::filesystem::path _directory;
    std::string _sourceName;
    std::string _drivenName;
    Document* _source {nullptr};
    Document* _driven {nullptr};
    FeatureTest* _sourceObject {nullptr};
    FeatureTest* _drivenObject {nullptr};
};

}  // namespace

TEST_F(DeferredExternalRecomputeTest, propagatesOnForeignOwnerThreadUnderLifecyclePin)
{
    int touchCount = 0;
    std::thread::id touchedThread;
    bool closeAdmissionActive = false;
    fastsignals::scoped_connection connection =
        _driven->signalTouchedObject.connect([&](const DocumentObject& object) {
            if (&object == _drivenObject) {
                ++touchCount;
                touchedThread = std::this_thread::get_id();
                closeAdmissionActive = _driven->collaborationService().closeAdmissionActive();
            }
        });

    _sourceObject->Float.setValue(42.0);
    static_cast<void>(_source->recompute());
    _driven->executionLane()->dispatchToOwner([] {});

    EXPECT_EQ(touchCount, 1);
    EXPECT_EQ(touchedThread, _driven->executionLane()->ownerThreadId());
    // The lifetime pin covers the mutation and is released before the signal,
    // so this observer can close the document. Non-owner close is still refused
    // for the duration of the owner dispatch.
    EXPECT_FALSE(closeAdmissionActive);
    EXPECT_TRUE(_drivenObject->isTouched());
}

namespace
{

class ScopedRecomputeMode
{
public:
    ScopedRecomputeMode()
        : _preferences(GetApplication().GetParameterGroupByPath(
              "User parameter:BaseApp/Preferences/General"))
        , _previous(_preferences->GetBool("FineGrainedRecompute", true))
    {}

    ~ScopedRecomputeMode()
    {
        set(_previous);
    }

    void set(bool fineGrained)
    {
        _preferences->SetBool("FineGrainedRecompute", fineGrained);
    }

private:
    ParameterGrp::handle _preferences;
    bool _previous;
};

}  // namespace

TEST_F(DeferredExternalRecomputeTest, sortedDependenciesFollowAnExternalLinkBackToTheOwner)
{
    auto* prerequisite = _driven->addObject<FeatureTest>("LocalPrerequisite");
    auto* consumer = _driven->addObject<FeatureTest>("LocalConsumer");
    ASSERT_NE(prerequisite, nullptr);
    ASSERT_NE(consumer, nullptr);
    auto* outward = dynamic_cast<PropertyXLink*>(
        consumer->addDynamicProperty("App::PropertyXLink", "ExternalDependency"));
    auto* inward = dynamic_cast<PropertyXLink*>(
        _sourceObject->addDynamicProperty("App::PropertyXLink", "LocalDependency"));
    ASSERT_NE(outward, nullptr);
    ASSERT_NE(inward, nullptr);
    outward->setValue(_sourceObject);
    inward->setValue(prerequisite);

    ScopedRecomputeMode mode;
    constexpr int sorted = Document::DepSort | Document::DepNoCycle;
    const std::vector<DocumentObject*> full {prerequisite, _sourceObject, consumer};
    const std::vector<DocumentObject*> localOnly {consumer};
    for (bool fineGrained : {false, true}) {
        SCOPED_TRACE(fineGrained);
        mode.set(fineGrained);
        EXPECT_EQ(Document::getDependencyList({consumer}, sorted), full);
        EXPECT_EQ(Document::getDependencyList({consumer}, sorted | Document::DepNoXLinked),
                  localOnly);
        EXPECT_TRUE(std::ranges::is_permutation(Document::getDependencyList({consumer}, 0), full));
        EXPECT_EQ(Document::getDependencyList({consumer}, Document::DepNoXLinked), localOnly);
    }
}

TEST_F(DeferredExternalRecomputeTest, asyncRecomputeWithForeignInputAndLocalPrerequisite)
{
    auto* prerequisite = _driven->addObject<FeatureTest>("LocalPrerequisite");
    auto* consumer = _driven->addObject<FeatureTest>("LocalConsumer");
    ASSERT_TRUE(prerequisite && consumer);
    auto* inward = dynamic_cast<PropertyXLink*>(
        _sourceObject->addDynamicProperty("App::PropertyXLink", "LocalDependency"));
    ASSERT_NE(inward, nullptr);
    inward->setValue(prerequisite);
    // The local prerequisite also appears through the foreign expression path.
    consumer->Source1.setValue(prerequisite);
    consumer->setExpression(
        ObjectIdentifier(consumer->Float),
        std::shared_ptr<Expression>(Expression::parse(
            consumer, _sourceName + "#SourceObj.Float")));

    ScopedRecomputeMode mode;
    for (bool fineGrained : {false, true}) {
        SCOPED_TRACE(fineGrained);
        mode.set(fineGrained);
        prerequisite->touch();
        consumer->touch();
        {
            // Refuse the plan while its foreign input is recomputing, then let the caller retry.
            _source->executionLane()->dispatchToOwner(
                [&] { _source->setStatus(Document::Recomputing, true); });
            const Base::ScopeGuard clearStatus([&] {
                _source->executionLane()->dispatchToOwner(
                    [&] { _source->setStatus(Document::Recomputing, false); });
            });
            std::unique_ptr<RecomputeHandle> unexpected;
            EXPECT_THROW(unexpected = _driven->recomputeAsync({consumer}, true), Base::RuntimeError);
            if (unexpected) {
                static_cast<void>(unexpected->wait(tests::scaledTimeout(std::chrono::seconds(30))));
            }
        }
        auto handle = _driven->recomputeAsync({consumer}, true);
        const auto snapshot = handle->wait(tests::scaledTimeout(std::chrono::seconds(30)));
        ASSERT_EQ(snapshot.state, DocumentRecomputeState::Completed) << snapshot.diagnostic;
        ASSERT_EQ(snapshot.features.size(), 2U);
        for (const char* name : {"LocalConsumer", "LocalPrerequisite"}) {
            const auto planned = std::ranges::find(snapshot.features, name,
                                                    &DocumentRecomputeFeatureSnapshot::featureId);
            ASSERT_NE(planned, snapshot.features.end()) << name;
            EXPECT_EQ(planned->state, DocumentRecomputeFeatureState::Committed) << name;
        }
        EXPECT_DOUBLE_EQ(consumer->Float.getValue(), 6.0);
    }
}

TEST_F(DeferredExternalRecomputeTest, asyncRecomputeRetriesAfterForeignDocumentWork)
{
    auto* prerequisite = _source->addObject<FeatureTest>("ForeignPrerequisite");
    ASSERT_NE(prerequisite, nullptr);
    _sourceObject->Source1.setValue(prerequisite);
    static_cast<void>(_source->recompute());

    ScopedRecomputeMode mode;
    for (bool fineGrained : {false, true}) {
        SCOPED_TRACE(fineGrained);
        mode.set(fineGrained);
        for (auto status : {Document::Recomputing, Document::Restoring, Document::Importing}) {
            SCOPED_TRACE(status);
            _source->executionLane()->dispatchToOwner([&] { _source->setStatus(status, true); });
            const Base::ScopeGuard clearStatus([&] {
                _source->executionLane()->dispatchToOwner(
                    [&] { _source->setStatus(status, false); });
            });
            EXPECT_THROW(static_cast<void>(_driven->recomputeAsync({_drivenObject}, true)),
                         Base::RuntimeError);
            EXPECT_DOUBLE_EQ(_drivenObject->Float.getValue(), 6.0);
        }

        const auto handle = _driven->recomputeAsync({_drivenObject}, true);
        const auto result = handle->wait(tests::scaledTimeout(std::chrono::seconds(30)));
        ASSERT_EQ(result.state, DocumentRecomputeState::Completed) << result.diagnostic;
        ASSERT_EQ(result.features.size(), 1U);
        EXPECT_EQ(result.features.front().featureId, "DrivenObj");
        EXPECT_EQ(result.features.front().state, DocumentRecomputeFeatureState::Committed);
        EXPECT_DOUBLE_EQ(_drivenObject->Float.getValue(), 6.0);
    }
}

TEST_F(DeferredExternalRecomputeTest, asyncRecomputeTraversesSharedForeignPrerequisite)
{
    auto* prerequisite = _source->addObject<FeatureTest>("ForeignPrerequisite");
    auto* second = _source->addObject<FeatureTest>("SecondForeignInput");
    ASSERT_TRUE(prerequisite && second);
    _sourceObject->Source1.setValue(prerequisite);
    second->Source1.setValue(prerequisite);
    auto* firstLink = dynamic_cast<PropertyXLink*>(
        _drivenObject->addDynamicProperty("App::PropertyXLink", "FirstForeignInput"));
    auto* secondLink = dynamic_cast<PropertyXLink*>(
        _drivenObject->addDynamicProperty("App::PropertyXLink", "SecondForeignInput"));
    ASSERT_TRUE(firstLink && secondLink);
    firstLink->setValue(_sourceObject);
    secondLink->setValue(second);
    static_cast<void>(_source->recompute());

    ScopedRecomputeMode mode;
    for (bool fineGrained : {false, true}) {
        SCOPED_TRACE(fineGrained);
        mode.set(fineGrained);
        _drivenObject->touch();
        const auto handle = _driven->recomputeAsync({_drivenObject}, true);
        const auto result = handle->wait(tests::scaledTimeout(std::chrono::seconds(30)));
        ASSERT_EQ(result.state, DocumentRecomputeState::Completed) << result.diagnostic;
        ASSERT_EQ(result.features.size(), 1U);
        EXPECT_EQ(result.features.front().featureId, "DrivenObj");
        EXPECT_EQ(result.features.front().state, DocumentRecomputeFeatureState::Committed);
        EXPECT_DOUBLE_EQ(_drivenObject->Float.getValue(), 6.0);
        EXPECT_EQ(firstLink->getValue(), _sourceObject);
        EXPECT_EQ(secondLink->getValue(), second);
    }
}

TEST_F(DeferredExternalRecomputeTest, isolatedPlanKeepsOnlySelectedLocalDependencyEdges)
{
    auto* prerequisite = _driven->addObject<FeatureTest>("LocalPrerequisite");
    auto* inputOnly = _driven->addObject<FeatureTest>("InputOnly");
    ASSERT_NE(prerequisite, nullptr);
    ASSERT_NE(inputOnly, nullptr);
    _drivenObject->Source1.setValue(prerequisite);
    inputOnly->Float.setStatus(Property::Input, true);
    _drivenObject->setExpression(
        ObjectIdentifier(_drivenObject->Float),
        std::shared_ptr<Expression>(Expression::parse(_drivenObject, "InputOnly.Float")));
    auto* external = dynamic_cast<PropertyXLink*>(
        _drivenObject->addDynamicProperty("App::PropertyXLink", "ExternalDependency"));
    ASSERT_NE(external, nullptr);
    external->setValue(_sourceObject);

    ScopedRecomputeMode mode;
    for (bool fineGrained : {false, true}) {
        SCOPED_TRACE(fineGrained);
        mode.set(fineGrained);
        const auto plan = Internal::makeGenericIsolatedRecomputeRequest(
            *_driven, {prerequisite, inputOnly, _drivenObject}, "local dependency test", "plan:");
        ASSERT_EQ(plan.features.size(), 3u);
        const auto consumer = std::ranges::find(plan.features, "DrivenObj",
                                                &DocumentRecomputeFeatureRequest::featureId);
        ASSERT_NE(consumer, plan.features.end());
        const std::vector<std::string> expected = fineGrained
            ? std::vector<std::string> {"LocalPrerequisite"}
            : std::vector<std::string> {"InputOnly", "LocalPrerequisite"};
        EXPECT_EQ(consumer->dependencies, expected);
    }
}

TEST_F(DeferredExternalRecomputeTest, isolatedPlanPreservesMixedXLinkListDependencies)
{
    auto* first = _driven->addObject<FeatureTest>("A_Local");
    auto* second = _driven->addObject<FeatureTest>("B_Local");
    auto* hidden = _driven->addObject<FeatureTest>("H_Hidden");
    auto* unselected = _driven->addObject<FeatureTest>("Unselected");
    auto* listConsumer = _driven->addObject<FeatureTest>("Z_ListConsumer");
    auto* subConsumer = _driven->addObject<FeatureTest>("Z_SubConsumer");
    ASSERT_TRUE(first && second && hidden && unselected && listConsumer && subConsumer);
    second->Source1.setValue(first);

    for (const auto& [consumer, type] : {
             std::pair {listConsumer, "App::PropertyXLinkList"},
             std::pair {subConsumer, "App::PropertyXLinkSubList"}}) {
        auto* links = dynamic_cast<PropertyXLinkSubList*>(
            consumer->addDynamicProperty(type, "MixedLinks"));
        auto* hiddenLinks = dynamic_cast<PropertyXLinkSubList*>(
            consumer->addDynamicProperty(type, "HiddenLinks"));
        ASSERT_TRUE(links && hiddenLinks);
        hiddenLinks->setScope(LinkScope::Hidden);
        links->setValues(std::vector<DocumentObject*> {
            second, _sourceObject, first, second, unselected});
        hiddenLinks->setValues(std::vector<DocumentObject*> {hidden, _sourceObject});
        ASSERT_EQ(links->getSize(), 5);
        const std::vector<DocumentObject*> expectedTargets {
            second, _sourceObject, first, second, unselected};
        std::vector<DocumentObject*> listed;
        links->getLinks(listed);
        EXPECT_EQ(listed, expectedTargets);
        listed.clear();
        std::vector<std::string> subnames;
        links->getLinks(listed, false, &subnames);
        EXPECT_EQ(listed, expectedTargets);
        EXPECT_EQ(subnames, std::vector<std::string>(expectedTargets.size()));
        listed.clear();
        hiddenLinks->getLinks(listed);
        EXPECT_TRUE(listed.empty());
        hiddenLinks->getLinks(listed, true);
        EXPECT_EQ(listed, (std::vector<DocumentObject*> {hidden, _sourceObject}));
        // Exercise the same plan after the normal outgoing-list cache is warm.
        static_cast<void>(consumer->getOutList());
    }

    ScopedRecomputeMode mode;
    for (bool fineGrained : {false, true}) {
        SCOPED_TRACE(fineGrained);
        mode.set(fineGrained);
        const auto plan = Internal::makeGenericIsolatedRecomputeRequest(
            *_driven, {subConsumer, hidden, second, listConsumer, first},
            "mixed link list test", "plan:");
        std::vector<std::string> order;
        for (const auto& feature : plan.features) { order.push_back(feature.featureId); }
        EXPECT_EQ(order, (std::vector<std::string> {
            "A_Local", "B_Local", "H_Hidden", "Z_ListConsumer", "Z_SubConsumer"}));
        const auto secondNode = std::ranges::find(plan.features, "B_Local",
                                                  &DocumentRecomputeFeatureRequest::featureId);
        ASSERT_NE(secondNode, plan.features.end());
        EXPECT_EQ(secondNode->dependencies, (std::vector<std::string> {"A_Local"}));
        for (const char* name : {"Z_ListConsumer", "Z_SubConsumer"}) {
            const auto node = std::ranges::find(plan.features, name,
                                                &DocumentRecomputeFeatureRequest::featureId);
            ASSERT_NE(node, plan.features.end());
            EXPECT_EQ(node->dependencies, (std::vector<std::string> {"A_Local", "B_Local"}));
        }
    }
}

TEST_F(DeferredExternalRecomputeTest, staleForeignEpochSkipsExternalRecompute)
{
    ScopedRecomputeMode mode;
    int touches = 0;
    fastsignals::scoped_connection connection =
        _driven->signalTouchedObject.connect([&](const DocumentObject&) { ++touches; });
    for (bool fineGrained : {false, true}) {
        SCOPED_TRACE(fineGrained);
        mode.set(fineGrained);
        const auto initialIdentity = _driven->collaborationIdentity();
        _sourceObject->Float.setValue(fineGrained ? 42.0 : 43.0);
        settleSource([&] {
            const auto advanced = GetApplication().advanceDocumentCollaborationEpoch(
                *_driven, RecoverySnapshotSaveOptions {}, "external recompute epoch test"
            );
            EXPECT_EQ(advanced.instanceId, initialIdentity.instanceId);
            EXPECT_NE(advanced.lifecycleEpoch, initialIdentity.lifecycleEpoch);
        });
        _driven->executionLane()->dispatchToOwner([] {});
        EXPECT_EQ(touches, 0);
        EXPECT_FALSE(_drivenObject->isTouched());
    }
}

TEST_F(DeferredExternalRecomputeTest, foreignRestoreWithSameObjectIdSkipsExternalRecompute)
{
    ScopedRecomputeMode mode;
    auto* lane = _driven->executionLane();
    for (bool fineGrained : {false, true}) {
        SCOPED_TRACE(fineGrained);
        mode.set(fineGrained);
        const auto originalId = _drivenObject->getID();
        const auto originalIdentity = _driven->collaborationObjectIdentity(*_drivenObject);
        const auto originalDocument = _driven->collaborationIdentity();
        int touches = 0;
        fastsignals::scoped_connection connection;
        _sourceObject->Float.setValue(42.0);
        settleSource([&] {
            lane->dispatchToOwner([&] {
                _driven->restore((_directory / "driven.FCStd").string().c_str());
                _drivenObject = static_cast<FeatureTest*>(_driven->getObject("DrivenObj"));
                ASSERT_NE(_drivenObject, nullptr);
                EXPECT_EQ(_drivenObject->getID(), originalId);
                EXPECT_NE(_driven->collaborationObjectIdentity(*_drivenObject), originalIdentity);
                EXPECT_EQ(_driven->collaborationIdentity(), originalDocument);
                _drivenObject->purgeTouched();
                connection = _driven->signalTouchedObject.connect(
                    [&](const DocumentObject&) { ++touches; });
            });
        });
        lane->dispatchToOwner([] {});
        ASSERT_NE(_drivenObject, nullptr);
        EXPECT_EQ(touches, 0);
        EXPECT_FALSE(_drivenObject->isTouched());
        connection.disconnect();
        _sourceObject->Float.setValue(6.0);
        ASSERT_NO_FATAL_FAILURE(linkDrivenObject());
    }
}

namespace
{

std::function<void()> preClosingAction;

void runPreClosingAction()
{
    if (preClosingAction) {
        preClosingAction();
    }
}

DocumentPublicationSequence externalPublicationSequence(Document& document)
{
    const auto identity = document.collaborationRevisions().documentIdentity().value();
    return document.collaborationRevisions()
        .pollPublications({identity.documentInstanceId, identity.lifecycleEpoch, 0}, 0)
        .latestSequence;
}

struct PreClosingHookGuard
{
    ~PreClosingHookGuard()
    {
        preClosingAction = nullptr;
        Internal::DocumentCollaborationServiceTestAccess::setPreClosingHook(nullptr);
    }
};

}  // namespace

TEST_F(DocumentCollaborationServiceTest, closeRechecksPropertyFrameAfterAdmission)
{
    auto& application = GetApplication();
    const auto identity = _document->collaborationIdentity();
    PreClosingHookGuard resetHook;
    std::optional<Document::PropertyMutationFrameGuard> frame;
    preClosingAction = [&] { frame.emplace(*_document); };
    Internal::DocumentCollaborationServiceTestAccess::setPreClosingHook(&runPreClosingAction);

    EXPECT_FALSE(application.closeDocument(_documentName.c_str()));
    ASSERT_TRUE(frame);
    EXPECT_TRUE(_document->propertyMutationFrameActive());
    ASSERT_EQ(application.getDocument(_documentName.c_str()), _document);
    EXPECT_EQ(_document->collaborationIdentity(), identity);

    Internal::DocumentCollaborationServiceTestAccess::setPreClosingHook(nullptr);
    frame.reset();
    EXPECT_TRUE(application.closeDocument(_documentName.c_str()));
    EXPECT_EQ(application.getDocument(_documentName.c_str()), nullptr);
}

TEST_F(DocumentCollaborationServiceTest, closeRefusesActivePresentationAdmission)
{
    auto& application = GetApplication();
    const auto identity = _document->collaborationIdentity();
    {
        beginAtomicPresentationMutationTarget(*_document);
        Base::ScopeGuard release([&] { endAtomicPresentationMutationTarget(*_document); });
        ASSERT_TRUE(atomicPresentationMutationAdmissionHeldFor(*_document));
        EXPECT_FALSE(application.closeDocument(_documentName.c_str()));
        ASSERT_EQ(application.getDocument(_documentName.c_str()), _document);
        EXPECT_EQ(_document->collaborationIdentity(), identity);
    }
    EXPECT_TRUE(application.closeDocument(_documentName.c_str()));
    EXPECT_EQ(application.getDocument(_documentName.c_str()), nullptr);
}

TEST_F(DeferredExternalRecomputeTest, rollbackDoesNotPropagateExternalRecompute)
{
    int touches = 0;
    fastsignals::scoped_connection connection =
        _driven->signalTouchedObject.connect([&](const DocumentObject&) { ++touches; });
    _sourceObject->Float.setValue(42.0);
    settleSource([] {}, false);
    _driven->executionLane()->dispatchToOwner([] {});
    EXPECT_EQ(touches, 0);
    EXPECT_FALSE(_drivenObject->isTouched());
    EXPECT_FALSE(_source->getMutationReadiness().poisoned);
}

TEST_F(DeferredExternalRecomputeTest, throwingForeignTouchPoisonsTargetAndSource)
{
    fastsignals::scoped_connection connection =
        _driven->signalTouchedObject.connect([&](const DocumentObject&) {
            throw Base::RuntimeError("foreign touch observer failed");
        });
    _sourceObject->Float.setValue(42.0);
    static_cast<void>(_source->recompute());
    _driven->executionLane()->dispatchToOwner([] {});
    _source->executionLane()->dispatchToOwner([] {});
    EXPECT_TRUE(_drivenObject->isTouched());
    EXPECT_TRUE(_driven->getMutationReadiness().poisoned);
    EXPECT_TRUE(_source->getMutationReadiness().poisoned);
}

TEST_F(DeferredExternalRecomputeTest, foreignObserverDispatchesBackToSource)
{
    bool ran = false;
    fastsignals::scoped_connection connection =
        _driven->signalTouchedObject.connect([&](const DocumentObject& object) {
            if (&object != _drivenObject) {
                return;
            }
            _source->executionLane()->dispatchToOwner([&] { ran = true; }, true, true);
        });
    _sourceObject->Float.setValue(11.0);
    static_cast<void>(_source->recompute());
    _driven->executionLane()->dispatchToOwner([] {});
    EXPECT_TRUE(ran);
    EXPECT_FALSE(_source->getMutationReadiness().poisoned);
    EXPECT_FALSE(_driven->getMutationReadiness().poisoned);
}

TEST_F(DeferredExternalRecomputeTest, foreignAdmissionDefersTouchUntilTargetClears)
{
    const auto otherName = GetApplication().getUniqueDocumentName("ExtRecomputeOther");
    Document* other = GetApplication().newDocument(otherName.c_str(), "Other");
    ASSERT_NE(other, nullptr);
    struct CloseOther
    {
        std::string name;
        ~CloseOther()
        {
            if (GetApplication().getDocument(name.c_str())) {
                GetApplication().closeDocument(name.c_str());
            }
        }
    } closeOther {otherName};

    int touches = 0;
    fastsignals::scoped_connection connection =
        _driven->signalTouchedObject.connect([&](const DocumentObject& object) {
            if (&object == _drivenObject) {
                ++touches;
            }
        });
    std::promise<void> entered;
    std::promise<void> release;
    auto enteredFuture = entered.get_future();
    auto releaseFuture = release.get_future();
    auto blocker = _driven->executionLane()->postToOwner([&] {
        entered.set_value();
        releaseFuture.wait();
    });
    enteredFuture.wait();

    _sourceObject->Float.setValue(42.0);
    static_cast<void>(_source->recompute());
    beginAtomicPresentationMutationTarget(*other);
    release.set_value();
    blocker.wait();
    _driven->executionLane()->dispatchToOwner([] {});
    EXPECT_EQ(touches, 0);
    EXPECT_FALSE(_driven->getMutationReadiness().poisoned);
    EXPECT_FALSE(_source->getMutationReadiness().poisoned);

    endAtomicPresentationMutationTarget(*other);
    _driven->executionLane()->dispatchToOwner([] {});
    EXPECT_EQ(touches, 1);
    EXPECT_TRUE(_drivenObject->isTouched());
    EXPECT_FALSE(_driven->getMutationReadiness().poisoned);
    EXPECT_FALSE(_source->getMutationReadiness().poisoned);
}

TEST_F(DeferredExternalRecomputeTest, closeDuringBarrierSkipsWithoutPoison)
{
    _sourceObject->Float.setValue(15.0);
    settleSource([&] {
        ASSERT_TRUE(GetApplication().closeDocument(_drivenName.c_str()));
    });
    _driven = nullptr;
    _drivenObject = nullptr;
    EXPECT_FALSE(_source->getMutationReadiness().poisoned);
}

TEST_F(DeferredExternalRecomputeTest, refusedCloseReplaysQueuedExternalRecompute)
{
    int touches = 0;
    fastsignals::scoped_connection connection =
        _driven->signalTouchedObject.connect([&](const DocumentObject& object) {
            if (&object == _drivenObject) {
                ++touches;
            }
        });
    const auto before = externalPublicationSequence(*_driven);
    PreClosingHookGuard guard;
    preClosingAction = [&] {
        _sourceObject->Float.setValue(9.0);
        static_cast<void>(_source->recompute());
        throw Base::RuntimeError("pre-closing external recompute test");
    };
    Internal::DocumentCollaborationServiceTestAccess::setPreClosingHook(&runPreClosingAction);
    EXPECT_THROW(GetApplication().closeDocument(_drivenName.c_str()), Base::RuntimeError);
    _driven->executionLane()->dispatchToOwner([] {});
    _source->executionLane()->dispatchToOwner([] {});
    EXPECT_EQ(touches, 1);
    EXPECT_TRUE(_drivenObject->isTouched());
    EXPECT_GT(externalPublicationSequence(*_driven), before);
    EXPECT_FALSE(_driven->getMutationReadiness().poisoned);
    EXPECT_FALSE(_source->getMutationReadiness().poisoned);
}

TEST_F(DeferredExternalRecomputeTest, irrevocableCloseDropsQueuedExternalRecompute)
{
    int touches = 0;
    fastsignals::scoped_connection connection =
        _driven->signalTouchedObject.connect([&](const DocumentObject&) { ++touches; });
    PreClosingHookGuard guard;
    preClosingAction = [&] {
        _sourceObject->Float.setValue(8.0);
        static_cast<void>(_source->recompute());
    };
    Internal::DocumentCollaborationServiceTestAccess::setPreClosingHook(&runPreClosingAction);
    ASSERT_TRUE(GetApplication().closeDocument(_drivenName.c_str()));
    _driven = nullptr;
    _drivenObject = nullptr;
    _source->executionLane()->dispatchToOwner([] {});
    EXPECT_EQ(touches, 0);
    EXPECT_FALSE(_source->getMutationReadiness().poisoned);
}

TEST_F(DeferredExternalRecomputeTest, poisonWithoutSourceIdentityIsIgnored)
{
    CollaborationDeferredExternalRecompute record;
    Internal::DocumentStructuralCompatibilityTestAccess::poisonDeferredExternalRecomputeSource(
        record);
    _source->executionLane()->dispatchToOwner([] {});
    EXPECT_FALSE(_source->getMutationReadiness().poisoned);
}

TEST_F(DeferredExternalRecomputeTest, poisonWithoutSourceLaneIsIgnored)
{
    CollaborationDeferredExternalRecompute record;
    record.sourceDocument.instanceId = 0x7ffffff0;
    record.sourceLifetimeGate = documentLifetimeGate(*_source);
    Internal::DocumentStructuralCompatibilityTestAccess::poisonDeferredExternalRecomputeSource(
        record);
    _source->executionLane()->dispatchToOwner([] {});
    EXPECT_FALSE(_source->getMutationReadiness().poisoned);
}

TEST_F(DeferredExternalRecomputeTest, poisonWithExpiredSourceLifetimeIsIgnored)
{
    CollaborationDeferredExternalRecompute record;
    record.sourceDocument = _source->collaborationIdentity();
    Internal::DocumentStructuralCompatibilityTestAccess::poisonDeferredExternalRecomputeSource(
        record);
    _source->executionLane()->dispatchToOwner([] {});
    EXPECT_FALSE(_source->getMutationReadiness().poisoned);
}

TEST_F(DeferredExternalRecomputeTest, poisonWithStaleSourceIdentityIsIgnored)
{
    CollaborationDeferredExternalRecompute record;
    record.sourceDocument = _source->collaborationIdentity();
    ++record.sourceDocument.lifecycleEpoch;
    record.sourceLifetimeGate = documentLifetimeGate(*_source);
    Internal::DocumentStructuralCompatibilityTestAccess::poisonDeferredExternalRecomputeSource(
        record);
    _source->executionLane()->dispatchToOwner([] {});
    EXPECT_FALSE(_source->getMutationReadiness().poisoned);
}

namespace
{
class PoisonRefusalLog final: public Base::ILogger
{
public:
    void sendLog(const std::string&, const std::string& message, Base::LogStyle level,
                 Base::IntendedRecipient, Base::ContentType) override
    {
        if (level == Base::LogStyle::Error
            && message.find("Deferred external recompute source poison refused by closing lane")
                != std::string::npos) {
            seen.store(true, std::memory_order_release);
        }
    }
    const char* name() override { return "PoisonRefusalLog"; }
    std::atomic<bool> seen {false};
};
}

TEST_F(DeferredExternalRecomputeTest, poisonDuringSourceLaneShutdownIsIgnored)
{
    const auto name = GetApplication().getUniqueDocumentName("ExtRecomputeClosing");
    Document* closing = GetApplication().newDocument(name.c_str(), "Closing");
    ASSERT_NE(closing, nullptr);
    struct CloseGuard
    {
        std::string name;
        ~CloseGuard()
        {
            if (GetApplication().getDocument(name.c_str())) {
                static_cast<void>(GetApplication().closeDocument(name.c_str()));
            }
        }
    } closeGuard {name};

    CollaborationDeferredExternalRecompute record;
    record.sourceDocument = closing->collaborationIdentity();
    record.sourceLifetimeGate = documentLifetimeGate(*closing);
    closing->executionLane()->requestShutdown("deferred external poison test");
    PoisonRefusalLog log;
    Base::Console().attachObserver(&log);
    Internal::DocumentStructuralCompatibilityTestAccess::poisonDeferredExternalRecomputeSource(
        record);
    Base::Console().detachObserver(&log);
    EXPECT_TRUE(log.seen.load(std::memory_order_acquire));
    EXPECT_FALSE(closing->getMutationReadiness().poisoned);
}

TEST_F(DeferredExternalRecomputeTest, executeDeferredRecordOutsideTargetOwnerIsIgnored)
{
    const auto record = deferredExternalRecord(*_driven, *_source, *_drivenObject);
    Internal::DocumentStructuralCompatibilityTestAccess::executeDeferredExternalRecompute(record);
    EXPECT_FALSE(_drivenObject->isTouched());
    EXPECT_FALSE(_driven->getMutationReadiness().poisoned);
}

TEST_F(DeferredExternalRecomputeTest, executeDeferredRecordWithMissingObjectIsIgnored)
{
    auto record = deferredExternalRecord(*_driven, *_source, *_drivenObject);
    record.objectId += 1000000;
    _driven->executionLane()->dispatchToOwner([&] {
        Internal::DocumentStructuralCompatibilityTestAccess::executeDeferredExternalRecompute(
            record);
    });
    EXPECT_FALSE(_drivenObject->isTouched());
    EXPECT_FALSE(_driven->getMutationReadiness().poisoned);
}

TEST_F(DeferredExternalRecomputeTest, executeDeferredRecordWithExpiredBacklinkIsIgnored)
{
    const auto record = deferredExternalRecord(*_driven, *_source, *_drivenObject);
    _driven->executionLane()->dispatchToOwner([&] {
        Internal::DocumentStructuralCompatibilityTestAccess::executeDeferredExternalRecompute(
            record);
    });
    EXPECT_FALSE(_drivenObject->isTouched());
    EXPECT_FALSE(_driven->getMutationReadiness().poisoned);
}

TEST_F(DeferredExternalRecomputeTest, executeDeferredRecordWithReplacedBacklinkIsIgnored)
{
    auto token =
        Internal::DocumentStructuralCompatibilityTestAccess::backlinkTarget(*_drivenObject).lock();
    ASSERT_NE(token, nullptr);
    auto record = deferredExternalRecord(*_driven, *_source, *_drivenObject, token);
    record.object = std::make_shared<Internal::RecomputeBacklinkTarget>();
    _driven->executionLane()->dispatchToOwner([&] {
        Internal::DocumentStructuralCompatibilityTestAccess::executeDeferredExternalRecompute(
            record);
    });
    EXPECT_FALSE(_drivenObject->isTouched());
    EXPECT_FALSE(_driven->getMutationReadiness().poisoned);
}

TEST_F(DeferredExternalRecomputeTest, executeDeferredRecordWithWrongAttachmentIsIgnored)
{
    auto token =
        Internal::DocumentStructuralCompatibilityTestAccess::backlinkTarget(*_drivenObject).lock();
    ASSERT_NE(token, nullptr);
    auto record = deferredExternalRecord(*_driven, *_source, *_drivenObject, token);
    ++record.attachmentId;
    _driven->executionLane()->dispatchToOwner([&] {
        Internal::DocumentStructuralCompatibilityTestAccess::executeDeferredExternalRecompute(
            record);
    });
    EXPECT_FALSE(_drivenObject->isTouched());
    EXPECT_FALSE(_driven->getMutationReadiness().poisoned);
}

TEST_F(DeferredExternalRecomputeTest, executeDeferredRecordWithWrongBacklinkObjectIsIgnored)
{
    auto token =
        Internal::DocumentStructuralCompatibilityTestAccess::backlinkTarget(*_drivenObject).lock();
    ASSERT_NE(token, nullptr);
    const auto record = deferredExternalRecord(*_driven, *_source, *_drivenObject, token);
    const auto saved = token->objectId;
    token->objectId = saved + 1;
    _driven->executionLane()->dispatchToOwner([&] {
        Internal::DocumentStructuralCompatibilityTestAccess::executeDeferredExternalRecompute(
            record);
    });
    token->objectId = saved;
    EXPECT_FALSE(_drivenObject->isTouched());
    EXPECT_FALSE(_driven->getMutationReadiness().poisoned);
}

TEST_F(DeferredExternalRecomputeTest, executeDeferredRecordWithWrongBacklinkDocumentIsIgnored)
{
    auto token =
        Internal::DocumentStructuralCompatibilityTestAccess::backlinkTarget(*_drivenObject).lock();
    ASSERT_NE(token, nullptr);
    const auto record = deferredExternalRecord(*_driven, *_source, *_drivenObject, token);
    const auto saved = token->documentInstanceId;
    ++token->documentInstanceId;
    _driven->executionLane()->dispatchToOwner([&] {
        Internal::DocumentStructuralCompatibilityTestAccess::executeDeferredExternalRecompute(
            record);
    });
    token->documentInstanceId = saved;
    EXPECT_FALSE(_drivenObject->isTouched());
    EXPECT_FALSE(_driven->getMutationReadiness().poisoned);
}

TEST_F(DeferredExternalRecomputeTest, executeDeferredRecordWithStaleTargetIdentityIsIgnored)
{
    auto record = deferredExternalRecord(*_driven, *_source, *_drivenObject);
    ++record.document.lifecycleEpoch;
    _driven->executionLane()->dispatchToOwner([&] {
        Internal::DocumentStructuralCompatibilityTestAccess::executeDeferredExternalRecompute(
            record);
    });
    EXPECT_FALSE(_drivenObject->isTouched());
    EXPECT_FALSE(_driven->getMutationReadiness().poisoned);
}

TEST_F(DeferredExternalRecomputeTest, settleSkipsBacklinksWithoutLiveTargets)
{
    ScopedRecomputeMode mode;
    mode.set(false);
    const auto backlinkCount =
        Internal::DocumentStructuralCompatibilityTestAccess::recomputeBacklinkCount(*_sourceObject);
    Internal::DocumentStructuralCompatibilityTestAccess::addRecomputeBacklink(
        *_sourceObject, {});
    auto unbound = std::make_shared<Internal::RecomputeBacklinkTarget>();
    Internal::DocumentStructuralCompatibilityTestAccess::addRecomputeBacklink(
        *_sourceObject, unbound);
    auto unreachable = std::make_shared<Internal::RecomputeBacklinkTarget>();
    unreachable->documentInstanceId = 0x7ffffff1;
    unreachable->lifetimeGate = documentLifetimeGate(*_source);
    Internal::DocumentStructuralCompatibilityTestAccess::addRecomputeBacklink(
        *_sourceObject, unreachable);
    auto missingDependent = std::make_shared<Internal::RecomputeBacklinkTarget>();
    missingDependent->documentInstanceId = _source->collaborationIdentity().instanceId;
    missingDependent->objectId = 0x7ffffff2;
    missingDependent->lifetimeGate = documentLifetimeGate(*_source);
    Internal::DocumentStructuralCompatibilityTestAccess::addRecomputeBacklink(
        *_sourceObject, missingDependent);
    settleSource([] {});
    EXPECT_FALSE(_source->getMutationReadiness().poisoned);
    Internal::DocumentStructuralCompatibilityTestAccess::truncateRecomputeBacklinks(
        *_sourceObject, backlinkCount);
    _drivenObject->purgeTouched();
}

TEST_F(DeferredExternalRecomputeTest, settleMergesRepeatedForeignBacklinks)
{
    ScopedRecomputeMode mode;
    mode.set(false);
    const auto backlinkCount =
        Internal::DocumentStructuralCompatibilityTestAccess::recomputeBacklinkCount(*_sourceObject);
    auto token = std::make_shared<Internal::RecomputeBacklinkTarget>();
    token->attached = true;
    token->ownerDocument = _driven;
    token->object = _drivenObject;
    token->documentInstanceId = _driven->collaborationIdentity().instanceId;
    token->lifetimeGate = documentLifetimeGate(*_driven);
    token->objectId = _drivenObject->getID();
    token->attachmentId = 0x1234;
    Internal::DocumentStructuralCompatibilityTestAccess::addRecomputeBacklink(
        *_sourceObject, token);
    Internal::DocumentStructuralCompatibilityTestAccess::addRecomputeBacklink(
        *_sourceObject, token);
    settleSource([] {});
    EXPECT_FALSE(_source->getMutationReadiness().poisoned);
    EXPECT_FALSE(_driven->getMutationReadiness().poisoned);
    Internal::DocumentStructuralCompatibilityTestAccess::truncateRecomputeBacklinks(
        *_sourceObject, backlinkCount);
    _drivenObject->purgeTouched();
}

TEST_F(DeferredExternalRecomputeTest, settleBreaksOnUnpairedPropertyBacklink)
{
    ScopedRecomputeMode mode;
    mode.set(true);
    const auto counts =
        Internal::DocumentStructuralCompatibilityTestAccess::propertyBacklinkCounts(*_sourceObject);
    Internal::DocumentStructuralCompatibilityTestAccess::addPropertyBacklinkWithoutToken(
        *_sourceObject);
    settleSource([] {});
    EXPECT_FALSE(_source->getMutationReadiness().poisoned);
    Internal::DocumentStructuralCompatibilityTestAccess::truncatePropertyBacklinks(
        *_sourceObject, counts.first, counts.second);
    _drivenObject->purgeTouched();
}

TEST_F(DeferredExternalRecomputeTest, settleFineGrainedEmptyTargetPropertyCapturesBacklink)
{
    ScopedRecomputeMode mode;
    mode.set(true);
    auto* local = _source->addObject<FeatureTest>("EmptyEdgeDependent");
    ASSERT_NE(local, nullptr);
    const auto counts =
        Internal::DocumentStructuralCompatibilityTestAccess::propertyBacklinkCounts(*_sourceObject);
    auto token = Internal::DocumentStructuralCompatibilityTestAccess::backlinkTarget(*local).lock();
    ASSERT_TRUE(token);
    Internal::DocumentStructuralCompatibilityTestAccess::addPropertyBacklink(
        *_sourceObject, token, "Float", "");
    settleSource([] {});
    EXPECT_FALSE(_source->getMutationReadiness().poisoned);
    EXPECT_TRUE(local->isTouched());
    Internal::DocumentStructuralCompatibilityTestAccess::truncatePropertyBacklinks(
        *_sourceObject, counts.first, counts.second);
    _drivenObject->purgeTouched();
}

TEST_F(DeferredExternalRecomputeTest, settleRawDocumentWithoutLaneStillTouchesLocalDependent)
{
    ScopedRecomputeMode mode;
    mode.set(false);
    auto raw = std::unique_ptr<Document, void (*)(Document*)>(
        Internal::DocumentStructuralCompatibilityTestAccess::createDocument("RawLocalSettle", "Raw"),
        [](Document* document) {
            Internal::DocumentCollaborationServiceTestAccess::unregisterDocumentLifetime(*document);
            Internal::DocumentStructuralCompatibilityTestAccess::destroyDocument(*document);
        });
    auto* source = raw->addObject<FeatureTest>("Source");
    auto* dependent = raw->addObject<FeatureTest>("Dependent");
    ASSERT_NE(source, nullptr);
    ASSERT_NE(dependent, nullptr);
    dependent->Source1.setValue(source);
    dependent->purgeTouched();
    Internal::DocumentStructuralCompatibilityTestAccess::settleWithoutBarrier(*raw, *source);
    EXPECT_TRUE(dependent->isTouched());
}

TEST_F(DeferredExternalRecomputeTest, settleOutsideBarrierEnqueuesImmediateBacklinks)
{
    ScopedRecomputeMode mode;
    mode.set(false);
    int touches = 0;
    fastsignals::scoped_connection connection =
        _driven->signalTouchedObject.connect([&](const DocumentObject& object) {
            if (&object == _drivenObject) {
                ++touches;
            }
        });
    Internal::DocumentStructuralCompatibilityTestAccess::settleWithoutBarrier(
        *_source, *_sourceObject);
    EXPECT_EQ(touches, 1);
    EXPECT_TRUE(_drivenObject->isTouched());
    _drivenObject->purgeTouched();
}

TEST_F(DeferredExternalRecomputeTest, settleCoarseGrainedMarksLocalDependent)
{
    ScopedRecomputeMode mode;
    mode.set(false);
    auto* local = _source->addObject<FeatureTest>("LocalCoarseDependent");
    ASSERT_NE(local, nullptr);
    local->Source1.setValue(_sourceObject);
    local->purgeTouched();
    settleSource([] {});
    EXPECT_TRUE(local->isTouched());
    _drivenObject->purgeTouched();
}

TEST_F(DeferredExternalRecomputeTest, settleRevalidatesLocalDependentAfterEarlierCallback)
{
    ScopedRecomputeMode mode;
    mode.set(false);
    auto* first = _source->addObject<FeatureTest>("FirstLocalDependent");
    auto* later = _source->addObject<FeatureTest>("LaterLocalDependent");
    ASSERT_NE(first, nullptr);
    ASSERT_NE(later, nullptr);
    first->Source1.setValue(_sourceObject);
    later->Source1.setValue(_sourceObject);
    first->purgeTouched();
    later->purgeTouched();
    bool removed = false;
    fastsignals::scoped_connection connection = _source->signalTouchedObject.connect(
        [&](const DocumentObject& touched) {
            if (&touched == first && !removed) {
                removed = true;
                _source->removeObject("LaterLocalDependent");
            }
        });
    Internal::DocumentStructuralCompatibilityTestAccess::settleWithoutBarrier(
        *_source, *_sourceObject);
    EXPECT_TRUE(removed);
    EXPECT_EQ(_source->getObject("LaterLocalDependent"), nullptr);
    _drivenObject->purgeTouched();
}

TEST_F(DeferredExternalRecomputeTest, settleFineGrainedMergesRepeatedPropertyBacklinks)
{
    ScopedRecomputeMode mode;
    mode.set(true);
    const auto counts =
        Internal::DocumentStructuralCompatibilityTestAccess::propertyBacklinkCounts(*_sourceObject);
    auto token = std::make_shared<Internal::RecomputeBacklinkTarget>();
    token->attached = true;
    token->ownerDocument = _driven;
    token->object = _drivenObject;
    token->documentInstanceId = _driven->collaborationIdentity().instanceId;
    token->objectId = _drivenObject->getID();
    token->attachmentId = 0x1234;
    token->lifetimeGate = documentLifetimeGate(*_driven);
    Internal::DocumentStructuralCompatibilityTestAccess::addPropertyBacklink(
        *_sourceObject, token, "A", "");
    Internal::DocumentStructuralCompatibilityTestAccess::addPropertyBacklink(
        *_sourceObject, token, "B", "");
    Internal::DocumentStructuralCompatibilityTestAccess::addPropertyBacklink(
        *_sourceObject, token, "A", "");
    settleSource([] {});
    EXPECT_FALSE(_source->getMutationReadiness().poisoned);
    Internal::DocumentStructuralCompatibilityTestAccess::truncatePropertyBacklinks(
        *_sourceObject, counts.first, counts.second);
    _drivenObject->purgeTouched();
}

TEST_F(DeferredExternalRecomputeTest, settleRawDocumentWithoutLaneOrIdentitySkipsBacklink)
{
    ScopedRecomputeMode mode;
    mode.set(false);
    auto raw = std::unique_ptr<Document, void (*)(Document*)>(
        Internal::DocumentStructuralCompatibilityTestAccess::createDocument(
            "RawSettleDocument", "Raw"),
        [](Document* document) {
            Internal::DocumentCollaborationServiceTestAccess::unregisterDocumentLifetime(*document);
            Internal::DocumentStructuralCompatibilityTestAccess::destroyDocument(*document);
        });
    auto* object = raw->addObject<FeatureTest>("RawSettleObject");
    ASSERT_NE(object, nullptr);
    auto token = std::make_shared<Internal::RecomputeBacklinkTarget>();
    token->documentInstanceId = 0x123456;
    token->lifetimeGate = documentLifetimeGate(*raw);
    Internal::DocumentStructuralCompatibilityTestAccess::addRecomputeBacklink(*object, token);
    Internal::DocumentStructuralCompatibilityTestAccess::settleWithoutBarrier(*raw, *object);
    EXPECT_FALSE(raw->getMutationReadiness().poisoned);
}

TEST_F(DeferredExternalRecomputeTest, settleSkipsBacklinkToClosingDocumentIdentity)
{
    ScopedRecomputeMode mode;
    mode.set(false);
    auto raw = std::unique_ptr<Document, void (*)(Document*)>(
        Internal::DocumentStructuralCompatibilityTestAccess::createDocument(
            "RawClosingDocument", "RawClosing"),
        [](Document* document) {
            Internal::DocumentCollaborationServiceTestAccess::unregisterDocumentLifetime(*document);
            Internal::DocumentStructuralCompatibilityTestAccess::destroyDocument(*document);
        });
    auto* object = raw->addObject<FeatureTest>("RawClosingObject");
    ASSERT_NE(object, nullptr);
    const auto identity = mutableCollaborationRegistry().registerDocument(*raw);
    ASSERT_TRUE(mutableCollaborationRegistry().markClosing(*raw).has_value());
    auto token = std::make_shared<Internal::RecomputeBacklinkTarget>();
    token->documentInstanceId = identity.instanceId;
    token->lifetimeGate = documentLifetimeGate(*raw);
    Internal::DocumentStructuralCompatibilityTestAccess::addRecomputeBacklink(*object, token);
    Internal::DocumentStructuralCompatibilityTestAccess::settleWithoutBarrier(*raw, *object);
    EXPECT_FALSE(raw->getMutationReadiness().poisoned);
    static_cast<void>(mutableCollaborationRegistry().closeDocument(*raw));
}

TEST_F(DeferredExternalRecomputeTest, enqueueWithoutTargetLaneIsIgnored)
{
    auto raw = std::unique_ptr<Document, void (*)(Document*)>(
        Internal::DocumentStructuralCompatibilityTestAccess::createDocument(
            "RawEnqueueDocument", "RawEnqueue"),
        [](Document* document) {
            Internal::DocumentCollaborationServiceTestAccess::unregisterDocumentLifetime(*document);
            Internal::DocumentStructuralCompatibilityTestAccess::destroyDocument(*document);
        });
    const auto identity = mutableCollaborationRegistry().registerDocument(*raw);
    CollaborationDeferredExternalRecompute record;
    record.document = identity;
    Internal::DocumentStructuralCompatibilityTestAccess::enqueueDeferredExternalRecompute(
        *_source, record);
    EXPECT_FALSE(_source->getMutationReadiness().poisoned);
    static_cast<void>(mutableCollaborationRegistry().closeDocument(*raw));
}

TEST_F(DeferredExternalRecomputeTest, deferredRetrySkipsRemovedTargetLane)
{
    const auto name = GetApplication().getUniqueDocumentName("ExtRetryRemoved");
    Document* closing = GetApplication().newDocument(name.c_str(), "Closing");
    ASSERT_NE(closing, nullptr);
    auto* object = closing->addObject<FeatureTest>("RetryRemovedObject");
    ASSERT_NE(object, nullptr);
    struct CloseGuard
    {
        std::string name;
        ~CloseGuard()
        {
            if (GetApplication().getDocument(name.c_str())) {
                static_cast<void>(GetApplication().closeDocument(name.c_str()));
            }
        }
    } closeGuard {name};

    auto token =
        Internal::DocumentStructuralCompatibilityTestAccess::backlinkTarget(*object).lock();
    ASSERT_NE(token, nullptr);
    const auto record = deferredExternalRecord(*closing, *_source, *object, token);
    beginAtomicPresentationMutationTarget(*_source);
    closing->executionLane()->dispatchToOwner([&] {
        Internal::DocumentStructuralCompatibilityTestAccess::executeDeferredExternalRecompute(
            record);
    });
    closing->shutdownExecutionLane();
    endAtomicPresentationMutationTarget(*_source);
    EXPECT_FALSE(closing->getMutationReadiness().poisoned);
    EXPECT_FALSE(_source->getMutationReadiness().poisoned);
}

TEST_F(DeferredExternalRecomputeTest, executeDeferredRecordStableReadOverflowPoisonsBoth)
{
    auto token =
        Internal::DocumentStructuralCompatibilityTestAccess::backlinkTarget(*_drivenObject).lock();
    ASSERT_NE(token, nullptr);
    const auto record = deferredExternalRecord(*_driven, *_source, *_drivenObject, token);
    struct DepthGuard
    {
        Document& document;
        ~DepthGuard()
        {
            Internal::DocumentStructuralCompatibilityTestAccess::setLifecycleMutationBlockDepth(
                document, 0);
        }
    } depthGuard {*_driven};
    Internal::DocumentStructuralCompatibilityTestAccess::setLifecycleMutationBlockDepth(
        *_driven, std::numeric_limits<unsigned int>::max());
    _driven->executionLane()->dispatchToOwner([&] {
        Internal::DocumentStructuralCompatibilityTestAccess::executeDeferredExternalRecompute(
            record);
    });
    _source->executionLane()->dispatchToOwner([] {});
    EXPECT_TRUE(_driven->getMutationReadiness().poisoned);
    EXPECT_TRUE(_source->getMutationReadiness().poisoned);
}

TEST_F(DeferredExternalRecomputeTest, executeDeferredRecordWithoutLifetimeGateIsIgnored)
{
    auto token =
        Internal::DocumentStructuralCompatibilityTestAccess::backlinkTarget(*_drivenObject).lock();
    ASSERT_NE(token, nullptr);
    auto record = deferredExternalRecord(*_driven, *_source, *_drivenObject, token);
    record.lifetimeGate = {};
    _driven->executionLane()->dispatchToOwner([&] {
        Internal::DocumentStructuralCompatibilityTestAccess::executeDeferredExternalRecompute(
            record);
    });
    EXPECT_FALSE(_drivenObject->isTouched());
    EXPECT_FALSE(_driven->getMutationReadiness().poisoned);
}

#if defined(FREECAD_DOCUMENTFILEWRITER_TEST_API)
TEST_F(DeferredExternalRecomputeTest, enqueueFailurePoisonsSource)
{
    const auto record = deferredExternalRecord(*_driven, *_source, *_drivenObject);
    Internal::failNextDeferredExternalEnqueue.store(1);
    Internal::DocumentStructuralCompatibilityTestAccess::enqueueDeferredExternalRecompute(
        *_source, record);
    _source->executionLane()->dispatchToOwner([] {});
    EXPECT_TRUE(_source->getMutationReadiness().poisoned);
}

TEST_F(DeferredExternalRecomputeTest, enqueueUnknownFailurePoisonsSource)
{
    const auto record = deferredExternalRecord(*_driven, *_source, *_drivenObject);
    Internal::failNextDeferredExternalEnqueue.store(2);
    Internal::DocumentStructuralCompatibilityTestAccess::enqueueDeferredExternalRecompute(
        *_source, record);
    _source->executionLane()->dispatchToOwner([] {});
    EXPECT_TRUE(_source->getMutationReadiness().poisoned);
}

TEST_F(DeferredExternalRecomputeTest, enqueueFailureWithStaleSourceIdentityDoesNotPoison)
{
    auto record = deferredExternalRecord(*_driven, *_source, *_drivenObject);
    ++record.sourceDocument.lifecycleEpoch;
    Internal::failNextDeferredExternalEnqueue.store(1);
    Internal::DocumentStructuralCompatibilityTestAccess::enqueueDeferredExternalRecompute(
        *_source, record);
    _source->executionLane()->dispatchToOwner([] {});
    EXPECT_FALSE(_source->getMutationReadiness().poisoned);
}

TEST_F(DeferredExternalRecomputeTest, enqueueAdmissionRefusalPoisonsSource)
{
    const auto record = deferredExternalRecord(*_driven, *_source, *_drivenObject);
    Internal::failNextDeferredExternalEnqueue.store(3);
    Internal::DocumentStructuralCompatibilityTestAccess::enqueueDeferredExternalRecompute(
        *_source, record);
    _source->executionLane()->dispatchToOwner([] {});
    EXPECT_TRUE(_source->getMutationReadiness().poisoned);
}

TEST_F(DeferredExternalRecomputeTest, executeFailureAfterPinPoisonsBoth)
{
    auto token =
        Internal::DocumentStructuralCompatibilityTestAccess::backlinkTarget(*_drivenObject).lock();
    ASSERT_NE(token, nullptr);
    const auto record = deferredExternalRecord(*_driven, *_source, *_drivenObject, token);
    Internal::failNextDeferredExternalExecute.store(true);
    _driven->executionLane()->dispatchToOwner([&] {
        Internal::DocumentStructuralCompatibilityTestAccess::executeDeferredExternalRecompute(
            record);
    });
    _source->executionLane()->dispatchToOwner([] {});
    EXPECT_TRUE(_driven->getMutationReadiness().poisoned);
    EXPECT_TRUE(_source->getMutationReadiness().poisoned);
}
#endif

TEST_F(DeferredExternalRecomputeTest, throwingTouchOnRawTargetWithClosingIdentitySkipsTargetPoison)
{
    auto raw = std::unique_ptr<Document, void (*)(Document*)>(
        Internal::DocumentStructuralCompatibilityTestAccess::createDocument(
            "RawSignalDocument", "RawSignal"),
        [](Document* document) {
            Internal::DocumentCollaborationServiceTestAccess::unregisterDocumentLifetime(*document);
            Internal::DocumentStructuralCompatibilityTestAccess::destroyDocument(*document);
        });
    const auto identity = mutableCollaborationRegistry().registerDocument(*raw);
    raw->startExecutionLane({identity.instanceId, identity.lifecycleEpoch});
    auto* object = raw->addObject<FeatureTest>("RawSignalObject");
    ASSERT_NE(object, nullptr);
    auto token =
        Internal::DocumentStructuralCompatibilityTestAccess::backlinkTarget(*object).lock();
    ASSERT_NE(token, nullptr);
    const auto record = deferredExternalRecord(*raw, *_source, *object, token);
    fastsignals::scoped_connection connection =
        raw->signalTouchedObject.connect([&](const DocumentObject& touched) {
            if (&touched != object) {
                return;
            }
            static_cast<void>(mutableCollaborationRegistry().markClosing(*raw));
            throw Base::RuntimeError("raw target touch observer failed");
        });
    raw->executionLane()->dispatchToOwner([&] {
        Internal::DocumentStructuralCompatibilityTestAccess::executeDeferredExternalRecompute(
            record);
    });
    _source->executionLane()->dispatchToOwner([] {});
    EXPECT_FALSE(raw->getMutationReadiness().poisoned);
    EXPECT_TRUE(_source->getMutationReadiness().poisoned);
    static_cast<void>(mutableCollaborationRegistry().closeDocument(*raw));
}

TEST_F(DeferredExternalRecomputeTest, mutationTargetRefusedWhileRecoveryQueued)
{
    std::optional<RecoveryAdmission> recovery(std::in_place);
    EXPECT_THROW(
        beginAtomicPresentationMutationTarget(*_source), Base::RuntimeError);
    recovery.reset();
}

TEST_F(DeferredExternalRecomputeTest, enqueueForDestroyedOwnerIsIgnored)
{
    const auto name = GetApplication().getUniqueDocumentName("ExtDestroyedOwner");
    Document* closing = GetApplication().newDocument(name.c_str(), "Closing");
    ASSERT_NE(closing, nullptr);
    auto* object = closing->addObject<FeatureTest>("DestroyedOwnerObject");
    ASSERT_NE(object, nullptr);
    struct CloseGuard
    {
        std::string name;
        ~CloseGuard()
        {
            if (GetApplication().getDocument(name.c_str())) {
                static_cast<void>(GetApplication().closeDocument(name.c_str()));
            }
        }
    } closeGuard {name};

    auto record = deferredExternalRecord(*closing, *_source, *object);
    closing->executionLane()->markOwnerDocumentDestroyed();
    Internal::DocumentStructuralCompatibilityTestAccess::enqueueDeferredExternalRecompute(
        *_source, record);
    closing->shutdownExecutionLane();
    EXPECT_FALSE(closing->getMutationReadiness().poisoned);
    EXPECT_FALSE(_source->getMutationReadiness().poisoned);
}

TEST_F(DeferredExternalRecomputeTest, enqueueAfterIrrevocableCloseIsIgnored)
{
    const auto name = GetApplication().getUniqueDocumentName("ExtIrrevocableClose");
    Document* closing = GetApplication().newDocument(name.c_str(), "Closing");
    ASSERT_NE(closing, nullptr);
    auto* object = closing->addObject<FeatureTest>("IrrevocableCloseObject");
    ASSERT_NE(object, nullptr);
    struct CloseGuard
    {
        std::string name;
        ~CloseGuard()
        {
            if (GetApplication().getDocument(name.c_str())) {
                static_cast<void>(GetApplication().closeDocument(name.c_str()));
            }
        }
    } closeGuard {name};

    auto record = deferredExternalRecord(*closing, *_source, *object);
    closing->executionLane()->commitApplicationClose();
    Internal::DocumentStructuralCompatibilityTestAccess::enqueueDeferredExternalRecompute(
        *_source, record);
    CollaborationDeferredExternalRecompute poisonRecord;
    poisonRecord.sourceDocument = closing->collaborationIdentity();
    poisonRecord.sourceLifetimeGate = documentLifetimeGate(*closing);
    Internal::DocumentStructuralCompatibilityTestAccess::poisonDeferredExternalRecomputeSource(
        poisonRecord);
    closing->shutdownExecutionLane();
    EXPECT_FALSE(closing->getMutationReadiness().poisoned);
    EXPECT_FALSE(_source->getMutationReadiness().poisoned);
}

TEST_F(DeferredExternalRecomputeTest, ownerThreadCloseAdmissionIgnoresOwnDispatch)
{
    std::atomic<bool> permitted {false};
    std::atomic<bool> began {false};
    _driven->executionLane()->dispatchToOwner([&] {
        permitted.store(_driven->executionLane()->permitsApplicationClose());
        began.store(_driven->executionLane()->tryBeginApplicationClose());
        _driven->executionLane()->cancelApplicationClose();
    });
    EXPECT_TRUE(permitted.load());
    EXPECT_TRUE(began.load());
    EXPECT_FALSE(_driven->getMutationReadiness().poisoned);
}

TEST_F(DeferredExternalRecomputeTest, settleKeepsTouchQueuedDuringReversibleCloseClaim)
{
    ScopedRecomputeMode mode;
    mode.set(false);
    ASSERT_TRUE(_driven->executionLane()->tryBeginApplicationClose());
    settleSource([] {});
    _driven->executionLane()->cancelApplicationClose();
    _driven->executionLane()->dispatchToOwner([] {});
    EXPECT_TRUE(_drivenObject->isTouched());
    _drivenObject->purgeTouched();
}

TEST_F(DeferredExternalRecomputeTest, mutationTargetRefusedWhileRefreshActive)
{
    LivePresentationRefreshScope refresh;
    ASSERT_TRUE(refresh.acquired());
    EXPECT_THROW(beginAtomicPresentationMutationTarget(*_source), Base::RuntimeError);
}

TEST_F(DeferredExternalRecomputeTest, settleQueuesBehindBusyTargetLane)
{
    ScopedRecomputeMode mode;
    mode.set(false);
    std::promise<void> entered;
    std::promise<void> release;
    auto enteredFuture = entered.get_future();
    auto releaseFuture = release.get_future();
    auto blocker = _driven->executionLane()->postToOwner([&] {
        entered.set_value();
        releaseFuture.wait();
    });
    struct ReleaseGuard
    {
        std::promise<void>& release;
        std::future<void>& blocker;
        ~ReleaseGuard()
        {
            try {
                release.set_value();
            }
            catch (const std::future_error&) {
            }
            if (blocker.valid()) {
                static_cast<void>(blocker.wait_for(std::chrono::seconds(15)));
            }
        }
    } releaseGuard {release, blocker};
    enteredFuture.wait();
    EXPECT_FALSE(_driven->executionLane()->permitsApplicationClose());
    EXPECT_FALSE(_driven->executionLane()->tryBeginApplicationClose());
    _driven->executionLane()->beginMarshalledCloseAdmission();
    EXPECT_TRUE(_driven->executionLane()->permitsApplicationClose());
    EXPECT_TRUE(_driven->executionLane()->tryBeginApplicationClose());
    _driven->executionLane()->cancelApplicationClose();
    _driven->executionLane()->endMarshalledCloseAdmission();
    auto queued = _driven->executionLane()->postToOwner([] {});
    settleSource([] {});
    release.set_value();
    blocker.wait();
    queued.wait();
    _driven->executionLane()->dispatchToOwner([] {});
    EXPECT_TRUE(_drivenObject->isTouched());
    _drivenObject->purgeTouched();
}

TEST_F(DeferredExternalRecomputeTest, enqueueWithoutSourceLaneDoesNotWait)
{
    auto raw = std::unique_ptr<Document, void (*)(Document*)>(
        Internal::DocumentStructuralCompatibilityTestAccess::createDocument(
            "RawSourceDocument", "RawSource"),
        [](Document* document) {
            Internal::DocumentCollaborationServiceTestAccess::unregisterDocumentLifetime(*document);
            Internal::DocumentStructuralCompatibilityTestAccess::destroyDocument(*document);
        });
    const auto identity = mutableCollaborationRegistry().registerDocument(*raw);
    auto record = deferredExternalRecord(*_driven, *_source, *_drivenObject);
    record.sourceDocument = identity;
    record.sourceLifetimeGate = documentLifetimeGate(*raw);
    _source->executionLane()->dispatchToOwner([&] {
        Internal::DocumentStructuralCompatibilityTestAccess::enqueueDeferredExternalRecompute(
            *_source, record);
    });
    EXPECT_FALSE(_driven->getMutationReadiness().poisoned);
    static_cast<void>(mutableCollaborationRegistry().closeDocument(*raw));
}

TEST_F(DeferredExternalRecomputeTest, rawDocumentTeardownUnregistersCollaborationLifetime)
{
    const auto before = App::Internal::documentConstructionLifetimeCountForTesting();
    {
        auto raw = std::unique_ptr<Document, void (*)(Document*)>(
            Internal::DocumentStructuralCompatibilityTestAccess::createDocument(
                "RawLifetimeDocument", "RawLifetime"),
            [](Document* document) {
                Internal::DocumentCollaborationServiceTestAccess::unregisterDocumentLifetime(
                    *document);
                Internal::DocumentStructuralCompatibilityTestAccess::destroyDocument(*document);
            });
        auto* object = raw->addObject<FeatureTest>("RawLifetimeObject");
        ASSERT_NE(object, nullptr);
    }
    EXPECT_EQ(App::Internal::documentConstructionLifetimeCountForTesting(), before);
}

TEST_F(DeferredExternalRecomputeTest, backlinkRemovalToleratesUnknownObjects)
{
    auto* stray = _source->addObject<FeatureTest>("StrayBacklinkLink");
    ASSERT_NE(stray, nullptr);
    Internal::DocumentStructuralCompatibilityTestAccess::removeBackLink(*_sourceObject, stray);
    Internal::DocumentStructuralCompatibilityTestAccess::removeBackLinkProp(
        *_sourceObject, "Float", stray, "Float");
    Internal::DocumentStructuralCompatibilityTestAccess::addBackLink(*_sourceObject, nullptr);
    Internal::DocumentStructuralCompatibilityTestAccess::addBackLinkProp(
        *_sourceObject, "Float", nullptr, "Float");
    Internal::DocumentStructuralCompatibilityTestAccess::removeBackLink(*_sourceObject, nullptr);
    Internal::DocumentStructuralCompatibilityTestAccess::removeBackLinkProp(
        *_sourceObject, "Float", nullptr, "Float");
    EXPECT_FALSE(_source->getMutationReadiness().poisoned);
    EXPECT_FALSE(stray->isTouched());
}

TEST_F(DeferredExternalRecomputeTest, settleFineGrainedRecomputesLocalDependent)
{
    ScopedRecomputeMode mode;
    mode.set(true);
    auto* local = _source->addObject<FeatureTest>("LocalDependent");
    ASSERT_NE(local, nullptr);
    local->Source1.setValue(_sourceObject);
    ASSERT_EQ(local->Source1.getValue(), _sourceObject);
    static_cast<void>(_source->recompute());
    local->purgeTouched();
    _sourceObject->Float.setValue(21.0);
    settleSource([] {});
    EXPECT_TRUE(local->isTouched());
    _drivenObject->purgeTouched();
}

TEST_F(DeferredExternalRecomputeTest, settleFineGrainedTouchedPropertyCapturesBacklink)
{
    ScopedRecomputeMode mode;
    mode.set(true);
    auto* local = _source->addObject<FeatureTest>("TouchedDependent");
    ASSERT_NE(local, nullptr);
    local->purgeTouched();
    ASSERT_FALSE(local->isTouched());
    Internal::DocumentStructuralCompatibilityTestAccess::addBackLinkProp(
        *_sourceObject, "Source1", local, "Float");
    Internal::DocumentStructuralCompatibilityTestAccess::markPropertyTouched(
        *_sourceObject, "Float");
    settleSource([] {});
    EXPECT_FALSE(_source->getMutationReadiness().poisoned);
    EXPECT_TRUE(local->isTouched());
    Internal::DocumentStructuralCompatibilityTestAccess::removeBackLinkProp(
        *_sourceObject, "Source1", local, "Float");
    _drivenObject->purgeTouched();
}

TEST_F(DeferredExternalRecomputeTest, enqueueWithoutLiveTargetIsIgnored)
{
    CollaborationDeferredExternalRecompute record;
    Internal::DocumentStructuralCompatibilityTestAccess::enqueueDeferredExternalRecompute(
        *_source, record);
    EXPECT_FALSE(_source->getMutationReadiness().poisoned);
}

TEST_F(DeferredExternalRecomputeTest, enqueueWithStaleTargetIdentityIsIgnored)
{
    auto record = deferredExternalRecord(*_driven, *_source, *_drivenObject);
    ++record.document.lifecycleEpoch;
    Internal::DocumentStructuralCompatibilityTestAccess::enqueueDeferredExternalRecompute(
        *_source, record);
    EXPECT_FALSE(_source->getMutationReadiness().poisoned);
}

TEST_F(DeferredExternalRecomputeTest, enqueueOnTargetOwnerRunsInline)
{
    auto record = deferredExternalRecord(*_driven, *_source, *_drivenObject);
    _driven->executionLane()->dispatchToOwner([&] {
        Internal::DocumentStructuralCompatibilityTestAccess::enqueueDeferredExternalRecompute(
            *_driven, record);
    });
    EXPECT_FALSE(_drivenObject->isTouched());
    EXPECT_FALSE(_driven->getMutationReadiness().poisoned);
}

namespace
{

struct ExternalWaitWakeupState
{
    std::mutex mutex;
    std::condition_variable changed;
    bool predicateEntered {false};
    bool publisherBlocked {false};
    bool completionPublished {false};
    bool releaseForeignTouch {false};
    bool foreignTouchEntered {false};
};

ExternalWaitWakeupState* externalWaitWakeupState {nullptr};

void externalWaitPredicateHook()
{
    auto* state = externalWaitWakeupState;
    if (!state) {
        return;
    }
    // Runs on the source owner while it holds the lane wait mutex, after the
    // drain predicate read false and before it blocks. A fixed completion
    // announces that it is waiting for that mutex; a buggy one publishes and
    // notifies while the mutex is still held.
    std::unique_lock lock(state->mutex);
    state->predicateEntered = true;
    state->changed.notify_all();
    state->changed.wait_for(lock, std::chrono::seconds(30), [&] {
        return state->publisherBlocked || state->completionPublished;
    });
}

void externalCompletionPublisherBlockedHook()
{
    auto* state = externalWaitWakeupState;
    if (!state) {
        return;
    }
    std::lock_guard lock(state->mutex);
    state->publisherBlocked = true;
    state->changed.notify_all();
}

void externalCompletionPublishedHook()
{
    auto* state = externalWaitWakeupState;
    if (!state) {
        return;
    }
    std::lock_guard lock(state->mutex);
    state->completionPublished = true;
    state->changed.notify_all();
}

class ScopedExternalWaitHooks
{
public:
    explicit ScopedExternalWaitHooks(ExternalWaitWakeupState& state)
    {
        externalWaitWakeupState = &state;
        Internal::externalWaitPredicateTestHook.store(
            &externalWaitPredicateHook, std::memory_order_release);
        Internal::externalCompletionPublisherBlockedTestHook.store(
            &externalCompletionPublisherBlockedHook, std::memory_order_release);
        Internal::externalRecomputeCompletionPublishedTestHook.store(
            &externalCompletionPublishedHook, std::memory_order_release);
    }

    ~ScopedExternalWaitHooks()
    {
        Internal::externalWaitPredicateTestHook.store(nullptr, std::memory_order_release);
        Internal::externalCompletionPublisherBlockedTestHook.store(
            nullptr, std::memory_order_release);
        Internal::externalRecomputeCompletionPublishedTestHook.store(
            nullptr, std::memory_order_release);
        externalWaitWakeupState = nullptr;
    }

    ScopedExternalWaitHooks(const ScopedExternalWaitHooks&) = delete;
    ScopedExternalWaitHooks& operator=(const ScopedExternalWaitHooks&) = delete;
};

}  // namespace

TEST_F(DeferredExternalRecomputeTest, completionPublishedUnderWaitMutexDoesNotLoseWakeup)
{
    ExternalWaitWakeupState state;
    ScopedExternalWaitHooks hooks(state);
    fastsignals::scoped_connection connection =
        _driven->signalTouchedObject.connect([&](const DocumentObject& object) {
            if (&object != _drivenObject) {
                return;
            }
            std::unique_lock lock(state.mutex);
            state.foreignTouchEntered = true;
            state.changed.notify_all();
            state.changed.wait(lock, [&] { return state.releaseForeignTouch; });
        });

    _sourceObject->Float.setValue(42.0);
    auto settle = std::async(std::launch::async, [&] { settleSource([] {}); });

    bool entered = false;
    {
        std::unique_lock lock(state.mutex);
        entered = state.changed.wait_for(lock, std::chrono::seconds(10), [&] {
            return state.predicateEntered && state.foreignTouchEntered;
        });
        // Release the foreign owner even when the wait above timed out, so the
        // completion can run and teardown cannot strand it.
        state.releaseForeignTouch = true;
        state.changed.notify_all();
    }
    EXPECT_TRUE(entered)
        << "source drain and foreign owner did not meet in the predicate-to-wait window";

    const auto firstStatus = settle.wait_for(std::chrono::seconds(10));
    const bool woke = firstStatus == std::future_status::ready;
    if (!woke) {
        // The completion was published and notified while the waiter still held
        // the wait mutex; nudge the lane so a lost wakeup cannot hang teardown.
        _source->executionLane()->wakeExternalWaiters();
        const auto cleanupStatus = settle.wait_for(std::chrono::seconds(10));
        EXPECT_EQ(cleanupStatus, std::future_status::ready)
            << "drain did not finish even after a cleanup wakeup";
    }
    EXPECT_TRUE(woke) << "completion notification was lost between predicate and wait";
    if (!woke) {
        settle.wait();
    }

    EXPECT_TRUE(state.foreignTouchEntered);
    EXPECT_TRUE(_drivenObject->isTouched());
    EXPECT_FALSE(_source->getMutationReadiness().poisoned);
    EXPECT_FALSE(_driven->getMutationReadiness().poisoned);
    {
        std::unique_lock lock(state.mutex);
        EXPECT_TRUE(state.changed.wait_for(lock, std::chrono::seconds(5), [&] {
            return state.completionPublished;
        }));
        EXPECT_TRUE(state.publisherBlocked || state.completionPublished)
            << "completion neither blocked on nor published around the wait mutex";
    }

    _drivenObject->purgeTouched();
}

TEST_F(DeferredExternalRecomputeTest, enqueueForShuttingDownLaneIsIgnored)
{
    const auto name = GetApplication().getUniqueDocumentName("ExtEnqueueClosing");
    Document* closing = GetApplication().newDocument(name.c_str(), "Closing");
    ASSERT_NE(closing, nullptr);
    struct CloseGuard
    {
        std::string name;
        ~CloseGuard()
        {
            if (GetApplication().getDocument(name.c_str())) {
                static_cast<void>(GetApplication().closeDocument(name.c_str()));
            }
        }
    } closeGuard {name};

    auto record = deferredExternalRecord(*closing, *_source, *_sourceObject);
    closing->executionLane()->requestShutdown("deferred external enqueue test");
    Internal::DocumentStructuralCompatibilityTestAccess::enqueueDeferredExternalRecompute(
        *_source, record);
    EXPECT_FALSE(closing->getMutationReadiness().poisoned);
    EXPECT_FALSE(_source->getMutationReadiness().poisoned);
}

TEST_F(DeferredExternalRecomputeTest, deferredRetryOnShuttingDownTargetLanePoisonsSource)
{
    const auto name = GetApplication().getUniqueDocumentName("ExtRetryClosing");
    Document* closing = GetApplication().newDocument(name.c_str(), "Closing");
    ASSERT_NE(closing, nullptr);
    auto* object = closing->addObject<FeatureTest>("RetryClosingObject");
    ASSERT_NE(object, nullptr);
    struct CloseGuard
    {
        std::string name;
        ~CloseGuard()
        {
            if (GetApplication().getDocument(name.c_str())) {
                static_cast<void>(GetApplication().closeDocument(name.c_str()));
            }
        }
    } closeGuard {name};

    auto token =
        Internal::DocumentStructuralCompatibilityTestAccess::backlinkTarget(*object).lock();
    ASSERT_NE(token, nullptr);
    const auto record = deferredExternalRecord(*closing, *_source, *object, token);
    beginAtomicPresentationMutationTarget(*_source);
    closing->executionLane()->dispatchToOwner([&] {
        Internal::DocumentStructuralCompatibilityTestAccess::executeDeferredExternalRecompute(
            record);
    });
    closing->executionLane()->requestShutdown("deferred external retry test");
    endAtomicPresentationMutationTarget(*_source);
    _source->executionLane()->dispatchToOwner([] {});
    EXPECT_FALSE(closing->getMutationReadiness().poisoned);
    EXPECT_TRUE(_source->getMutationReadiness().poisoned);
}

#if defined(FREECAD_DOCUMENTFILEWRITER_TEST_API)
TEST_F(DeferredExternalRecomputeTest, executeDeferredRecordPinFailurePoisonsSource)
{
    auto token =
        Internal::DocumentStructuralCompatibilityTestAccess::backlinkTarget(*_drivenObject).lock();
    ASSERT_NE(token, nullptr);
    const auto record = deferredExternalRecord(*_driven, *_source, *_drivenObject, token);
    Internal::DocumentCollaborationServiceTestAccess::failNextLifecycleOwnerInsert(true);
    _driven->executionLane()->dispatchToOwner([&] {
        Internal::DocumentStructuralCompatibilityTestAccess::executeDeferredExternalRecompute(
            record);
    });
    _source->executionLane()->dispatchToOwner([] {});
    EXPECT_FALSE(_driven->getMutationReadiness().poisoned);
    EXPECT_TRUE(_source->getMutationReadiness().poisoned);
}
#endif

namespace
{

// Installs the main-thread hooks closeDocument uses to take the provisional
// GUI lifetime-gate seal. Owner-thread signals queue here; dispatchToOwner
// drains them through the service hook.
class ScopedDeferredRecomputeGui
{
public:
    ScopedDeferredRecomputeGui()
        : _state(std::make_shared<State>(std::this_thread::get_id()))
    {
        current() = _state;
        _previous = App::Test::exchangeMainThreadSignalHooks({&isMain, &invoke, &service});
        _installed = true;
    }

    ~ScopedDeferredRecomputeGui()
    {
        if (!_installed) {
            return;
        }
        std::deque<std::shared_ptr<Task>> remaining;
        {
            std::lock_guard lock(_state->mutex);
            _state->stopped = true;
            remaining.swap(_state->tasks);
        }
        static_cast<void>(App::Test::exchangeMainThreadSignalHooks(_previous));
        _installed = false;
        if (current() == _state) {
            current().reset();
        }
        for (const auto& task : remaining) {
            finish(task, nullptr);
        }
    }

    ScopedDeferredRecomputeGui(const ScopedDeferredRecomputeGui&) = delete;
    ScopedDeferredRecomputeGui& operator=(const ScopedDeferredRecomputeGui&) = delete;

    [[nodiscard]] bool timedOut() const
    {
        std::lock_guard lock(_state->mutex);
        return _state->timedOut;
    }

private:
    struct Task
    {
        std::function<void()> callback;
        std::mutex mutex;
        std::condition_variable changed;
        std::exception_ptr failure;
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
        bool timedOut {false};
    };

    static std::shared_ptr<State>& current()
    {
        static std::shared_ptr<State> state;
        return state;
    }

    static void finish(const std::shared_ptr<Task>& task, std::exception_ptr failure)
    {
        {
            std::lock_guard lock(task->mutex);
            task->failure = std::move(failure);
            task->done = true;
        }
        task->changed.notify_all();
    }

    static bool isMain()
    {
        const auto state = current();
        return state && std::this_thread::get_id() == state->main;
    }

    static void invoke(std::function<void()>&& callback, const bool blocking)
    {
        const auto state = current();
        if (!state || std::this_thread::get_id() == state->main) {
            callback();
            return;
        }
        auto task = std::make_shared<Task>();
        task->callback = std::move(callback);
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
        if (!task->changed.wait_for(lock, std::chrono::seconds(15), [&] { return task->done; })) {
            std::lock_guard stateLock(state->mutex);
            state->timedOut = true;
            return;
        }
        if (task->failure) {
            std::rethrow_exception(task->failure);
        }
    }

    static void service(const std::chrono::milliseconds maxWait)
    {
        const auto state = current();
        if (!state || std::this_thread::get_id() != state->main) {
            return;
        }
        std::deque<std::shared_ptr<Task>> ready;
        {
            std::unique_lock lock(state->mutex);
            if (state->tasks.empty() && !state->stopped) {
                state->changed.wait_for(lock, maxWait, [&] {
                    return !state->tasks.empty() || state->stopped;
                });
            }
            ready.swap(state->tasks);
        }
        for (const auto& task : ready) {
            std::exception_ptr failure;
            try {
                MainThreadSignalConfig::BlockingInvokeScope blockingScope;
                task->callback();
            }
            catch (...) {
                failure = std::current_exception();
            }
            finish(task, std::move(failure));
        }
    }

    std::shared_ptr<State> _state;
    App::Test::MainThreadSignalHooks _previous {};
    bool _installed {false};
};

[[nodiscard]] bool lifetimeGateSealed(Document& document)
{
    const auto gate = Internal::DocumentCollaborationServiceTestAccess::lifetimeGate(
        document.collaborationService());
    if (!gate) {
        return false;
    }
    std::lock_guard lock(gate->mutex);
    return gate->sealed;
}

struct LaneWakeObservation
{
    explicit LaneWakeObservation(Document& document)
    {
        current() = this;
        gate = Internal::DocumentCollaborationServiceTestAccess::lifetimeGate(
            document.collaborationService());
        DocumentExecutionLane::setBeforeApplicationCloseWakeHookForTesting(&observe);
    }

    ~LaneWakeObservation()
    {
        DocumentExecutionLane::setBeforeApplicationCloseWakeHookForTesting(nullptr);
        if (current() == this) {
            current() = nullptr;
        }
    }

    LaneWakeObservation(const LaneWakeObservation&) = delete;
    LaneWakeObservation& operator=(const LaneWakeObservation&) = delete;

    std::shared_ptr<Internal::CollaborationServiceLifetimeGate> gate;
    bool ran {false};
    bool sealed {false};

private:
    static LaneWakeObservation*& current()
    {
        static LaneWakeObservation* observation = nullptr;
        return observation;
    }

    static void observe()
    {
        auto* self = current();
        if (!self) {
            return;
        }
        self->ran = true;
        if (!self->gate) {
            return;
        }
        std::lock_guard lock(self->gate->mutex);
        self->sealed = self->gate->sealed;
    }
};

[[nodiscard]] bool closeRefusedWithMessage(const std::string& name, std::string_view expected)
{
    try {
        static_cast<void>(GetApplication().closeDocument(name.c_str()));
    }
    catch (const Base::RuntimeError& error) {
        const char* message = error.what();
        return message && std::string_view(message).find(expected) != std::string_view::npos;
    }
    return false;
}

}  // namespace

TEST_F(DeferredExternalRecomputeTest, provisionalGuiSealReplaysTouchWhenCloseRefused)
{
    ScopedDeferredRecomputeGui gui;
    LaneWakeObservation wake(*_driven);
    int touches = 0;
    fastsignals::scoped_connection connection =
        _driven->signalTouchedObject.connect([&](const DocumentObject& object) {
            if (&object == _drivenObject) {
                ++touches;
            }
        });
    const auto before = externalPublicationSequence(*_driven);
    bool sealedDuringHook = false;
    PreClosingHookGuard guard;
    preClosingAction = [&] {
        sealedDuringHook = lifetimeGateSealed(*_driven);
        _sourceObject->Float.setValue(31.0);
        static_cast<void>(_source->recompute());
        throw Base::RuntimeError("pre-closing external recompute test");
    };
    Internal::DocumentCollaborationServiceTestAccess::setPreClosingHook(&runPreClosingAction);
    EXPECT_TRUE(closeRefusedWithMessage(_drivenName, "pre-closing external recompute test"));
    ASSERT_NE(GetApplication().getDocument(_drivenName.c_str()), nullptr);
    _driven->executionLane()->dispatchToOwner([] {});
    _source->executionLane()->dispatchToOwner([] {});
    EXPECT_FALSE(gui.timedOut());
    EXPECT_TRUE(sealedDuringHook);
    EXPECT_TRUE(wake.ran);
    EXPECT_FALSE(wake.sealed);
    EXPECT_EQ(touches, 1);
    EXPECT_TRUE(_drivenObject->isTouched());
    EXPECT_GT(externalPublicationSequence(*_driven), before);
    EXPECT_FALSE(_driven->getMutationReadiness().poisoned);
    EXPECT_FALSE(_source->getMutationReadiness().poisoned);
}

TEST_F(DeferredExternalRecomputeTest, provisionalGuiSealKeepsTouchQueuedBehindActiveDispatch)
{
    ScopedDeferredRecomputeGui gui;
    int touches = 0;
    fastsignals::scoped_connection connection =
        _driven->signalTouchedObject.connect([&](const DocumentObject& object) {
            if (&object == _drivenObject) {
                ++touches;
            }
        });
    const auto before = externalPublicationSequence(*_driven);
    std::promise<void> entered;
    std::promise<void> release;
    auto enteredFuture = entered.get_future();
    auto releaseFuture = release.get_future();
    bool released = false;
    auto releaseBlocker = [&] {
        if (!released) {
            released = true;
            try {
                release.set_value();
            }
            catch (const std::future_error&) {
            }
        }
    };
    auto blocker = _driven->executionLane()->postToOwner([&] {
        entered.set_value();
        releaseFuture.wait();
    });
    struct ReleaseGuard
    {
        std::function<void()> release;
        std::future<void>* blocker {nullptr};
        ~ReleaseGuard()
        {
            release();
            if (blocker && blocker->valid()) {
                static_cast<void>(blocker->wait_for(std::chrono::seconds(15)));
            }
        }
    } releaseGuard {releaseBlocker, &blocker};
    ASSERT_EQ(enteredFuture.wait_for(std::chrono::seconds(10)), std::future_status::ready);

    _sourceObject->Float.setValue(32.0);
    static_cast<void>(_source->recompute());

    bool hookRan = false;
    PreClosingHookGuard guard;
    preClosingAction = [&] { hookRan = true; };
    Internal::DocumentCollaborationServiceTestAccess::setPreClosingHook(&runPreClosingAction);
    EXPECT_FALSE(GetApplication().closeDocument(_drivenName.c_str()));
    EXPECT_FALSE(hookRan);
    EXPECT_FALSE(lifetimeGateSealed(*_driven));
    releaseBlocker();
    _driven->executionLane()->dispatchToOwner([] {});
    EXPECT_FALSE(gui.timedOut());
    EXPECT_EQ(touches, 1);
    EXPECT_TRUE(_drivenObject->isTouched());
    EXPECT_GT(externalPublicationSequence(*_driven), before);
    EXPECT_FALSE(_driven->getMutationReadiness().poisoned);
    EXPECT_FALSE(_source->getMutationReadiness().poisoned);
}

TEST_F(DeferredExternalRecomputeTest, provisionalGuiSealDropsTouchWhenCloseCommits)
{
    ScopedDeferredRecomputeGui gui;
    int touches = 0;
    fastsignals::scoped_connection connection =
        _driven->signalTouchedObject.connect([&](const DocumentObject&) { ++touches; });
    bool sealedDuringHook = false;
    PreClosingHookGuard guard;
    preClosingAction = [&] {
        sealedDuringHook = lifetimeGateSealed(*_driven);
        _sourceObject->Float.setValue(33.0);
        static_cast<void>(_source->recompute());
    };
    Internal::DocumentCollaborationServiceTestAccess::setPreClosingHook(&runPreClosingAction);
    ASSERT_TRUE(GetApplication().closeDocument(_drivenName.c_str()));
    _driven = nullptr;
    _drivenObject = nullptr;
    _source->executionLane()->dispatchToOwner([] {});
    EXPECT_FALSE(gui.timedOut());
    EXPECT_TRUE(sealedDuringHook);
    EXPECT_EQ(touches, 0);
    EXPECT_FALSE(_source->getMutationReadiness().poisoned);
}

namespace
{

void throwFromCloseWakeHook()
{
    throw std::runtime_error("close wake hook failure");
}

bool hooksReportNotMainThread()
{
    return false;
}

void invokeHookInline(std::function<void()>&& callback, bool)
{
    callback();
}

void serviceHookNoop(std::chrono::milliseconds)
{
}

}  // namespace

TEST_F(DeferredExternalRecomputeTest, guiCloseRefusedWhileForeignLifecycleAccessIsHeld)
{
    ScopedDeferredRecomputeGui gui;
    std::promise<void> pinned;
    std::promise<void> release;
    auto releaseFuture = release.get_future();
    std::atomic<bool> pinAcquired {false};
    std::thread holder([&] {
        auto pin = Internal::DocumentCollaborationServiceTestAccess::pinDocumentAccess(
            _driven->collaborationService());
        pinAcquired.store(static_cast<bool>(pin));
        pinned.set_value();
        releaseFuture.wait();
    });
    struct JoinGuard
    {
        std::promise<void>& release;
        std::thread& thread;
        ~JoinGuard()
        {
            try {
                release.set_value();
            }
            catch (const std::future_error&) {
            }
            if (thread.joinable()) {
                thread.join();
            }
        }
    } joinGuard {release, holder};

    pinned.get_future().wait();
    ASSERT_TRUE(pinAcquired.load());
#if defined(FREECAD_DOCUMENTFILEWRITER_TEST_API)
    DocumentExecutionLane::setBeforeApplicationCloseWakeHookForTesting(
        &throwFromCloseWakeHook);
#endif
    const bool closed = GetApplication().closeDocument(_drivenName.c_str());
#if defined(FREECAD_DOCUMENTFILEWRITER_TEST_API)
    DocumentExecutionLane::setBeforeApplicationCloseWakeHookForTesting(nullptr);
#endif
    EXPECT_FALSE(closed);
    EXPECT_NE(GetApplication().getDocument(_drivenName.c_str()), nullptr);
    EXPECT_FALSE(lifetimeGateSealed(*_driven));
}

TEST_F(DeferredExternalRecomputeTest, closeWithHooksFromNonMainThreadUsesHeadlessPath)
{
    auto previous = App::Test::exchangeMainThreadSignalHooks(
        {&hooksReportNotMainThread, &invokeHookInline, &serviceHookNoop});
    struct RestoreHooks
    {
        App::Test::MainThreadSignalHooks previous;
        ~RestoreHooks()
        {
            static_cast<void>(App::Test::exchangeMainThreadSignalHooks(previous));
        }
    } restore {previous};
    ASSERT_TRUE(GetApplication().closeDocument(_drivenName.c_str()));
    _driven = nullptr;
    _drivenObject = nullptr;
}

TEST(ExternalTouchAdmissionTest, foreignLeaseDefersUntilTheOwnerReleases)
{
    std::atomic<int> retries {0};
    auto lease = std::make_unique<CollaborationExternalTouchLease>([&] { ++retries; });
    ASSERT_TRUE(lease->acquired());
    std::thread other([&] {
        CollaborationExternalTouchLease deferred([&] { ++retries; });
        EXPECT_FALSE(deferred.acquired());
    });
    other.join();
    EXPECT_EQ(retries.load(), 0);
    lease.reset();
    EXPECT_EQ(retries.load(), 1);
}

TEST(ExternalTouchAdmissionTest, deferredLeaseWithoutRetryIsDropped)
{
    auto lease = std::make_unique<CollaborationExternalTouchLease>();
    ASSERT_TRUE(lease->acquired());
    std::thread other([] {
        CollaborationExternalTouchLease deferred;
        EXPECT_FALSE(deferred.acquired());
    });
    other.join();
    EXPECT_NO_THROW(lease.reset());
}

TEST(ExternalTouchAdmissionTest, throwingRetryDoesNotEscapeRelease)
{
    auto lease = std::make_unique<CollaborationExternalTouchLease>();
    ASSERT_TRUE(lease->acquired());
    std::thread other([] {
        CollaborationExternalTouchLease deferred([] {
            throw std::runtime_error("deferred external touch retry failed");
        });
        EXPECT_FALSE(deferred.acquired());
    });
    other.join();
    EXPECT_NO_THROW(lease.reset());
}

TEST(ExternalTouchAdmissionTest, nestedLeaseHoldsDeferredRetryUntilLastRelease)
{
    std::atomic<int> retries {0};
    auto outer = std::make_unique<CollaborationExternalTouchLease>();
    auto inner = std::make_unique<CollaborationExternalTouchLease>();
    ASSERT_TRUE(outer->acquired());
    ASSERT_TRUE(inner->acquired());
    std::thread other([&] {
        CollaborationExternalTouchLease deferred([&] { ++retries; });
        EXPECT_FALSE(deferred.acquired());
    });
    other.join();
    outer.reset();
    EXPECT_EQ(retries.load(), 0);
    inner.reset();
    EXPECT_EQ(retries.load(), 1);
}

TEST(ExternalTouchAdmissionTest, queuedRecoveryHoldsDeferredRetryUntilRelease)
{
    std::atomic<int> retries {0};
    auto lease = std::make_unique<CollaborationExternalTouchLease>();
    ASSERT_TRUE(lease->acquired());
    std::optional<RecoveryAdmission> recovery(std::in_place);
    std::thread other([&] {
        CollaborationExternalTouchLease deferred([&] { ++retries; });
        EXPECT_FALSE(deferred.acquired());
    });
    other.join();
    lease.reset();
    EXPECT_EQ(retries.load(), 0);
    recovery.reset();
    EXPECT_EQ(retries.load(), 1);
}

TEST_F(DeferredExternalRecomputeTest, mutationTargetHoldsForeignLeaseRetryUntilItEnds)
{
    std::atomic<int> retries {0};
    auto lease = std::make_unique<CollaborationExternalTouchLease>();
    ASSERT_TRUE(lease->acquired());
    std::thread other([&] {
        CollaborationExternalTouchLease deferred([&] { ++retries; });
        EXPECT_FALSE(deferred.acquired());
    });
    other.join();
    beginAtomicPresentationMutationTarget(*_source);
    lease.reset();
    EXPECT_EQ(retries.load(), 0);
    endAtomicPresentationMutationTarget(*_source);
    EXPECT_EQ(retries.load(), 1);
}

TEST_F(DeferredExternalRecomputeTest, mutationTargetOnOwningThreadRunsBesideLease)
{
    auto lease = std::make_unique<CollaborationExternalTouchLease>();
    ASSERT_TRUE(lease->acquired());
    EXPECT_NO_THROW(beginAtomicPresentationMutationTarget(*_source));
    endAtomicPresentationMutationTarget(*_source);
    lease.reset();
}

namespace
{
std::atomic<bool> admissionWaitObserved {false};
thread_local bool admissionWaitProbeArmed = false;
std::condition_variable admissionWaitCv;
std::mutex admissionWaitMutex;

void recordAdmissionWait()
{
    if (!admissionWaitProbeArmed) {
        return;
    }
    {
        std::lock_guard lock(admissionWaitMutex);
        admissionWaitObserved.store(true, std::memory_order_release);
    }
    admissionWaitCv.notify_all();
}

class AdmissionWaitProbe
{
public:
    AdmissionWaitProbe()
    {
        admissionWaitObserved.store(false, std::memory_order_release);
        Internal::setAdmissionBlockedHookForTesting(&recordAdmissionWait);
    }
    ~AdmissionWaitProbe()
    {
        Internal::setAdmissionBlockedHookForTesting(nullptr);
    }
    static void armCurrentThread() noexcept
    {
        admissionWaitProbeArmed = true;
    }
    bool wait()
    {
        std::unique_lock lock(admissionWaitMutex);
        return admissionWaitCv.wait_for(lock, tests::scaledTimeout(std::chrono::seconds(5)), [] {
            return admissionWaitObserved.load(std::memory_order_acquire);
        });
    }
};
}

TEST_F(DeferredExternalRecomputeTest, mutationTargetWaitsForForeignExternalTouch)
{
    auto lease = std::make_unique<CollaborationExternalTouchLease>();
    ASSERT_TRUE(lease->acquired());
    AdmissionWaitProbe blocked;
    std::atomic<bool> began {false};
    std::thread other([&] {
        AdmissionWaitProbe::armCurrentThread();
        beginAtomicPresentationMutationTarget(*_source);
        began.store(true);
        endAtomicPresentationMutationTarget(*_source);
    });
    struct JoinGuard
    {
        std::thread& thread;
        ~JoinGuard()
        {
            if (thread.joinable()) {
                thread.join();
            }
        }
    } joinGuard {other};
    EXPECT_TRUE(blocked.wait());
    EXPECT_FALSE(began.load());
    lease.reset();
    other.join();
    EXPECT_TRUE(began.load());
}

TEST_F(DeferredExternalRecomputeTest, recoveryAndRefreshYieldToForeignExternalTouch)
{
    auto lease = std::make_unique<CollaborationExternalTouchLease>();
    ASSERT_TRUE(lease->acquired());
    RecoveryAdmission recovery;
    EXPECT_FALSE(recovery.tryAcquire());
    {
        LivePresentationRefreshScope refresh;
        EXPECT_FALSE(refresh.acquired());
    }
    lease.reset();
    EXPECT_TRUE(recovery.tryAcquire());
    EXPECT_TRUE(recovery.tryAcquire());
}

TEST(ExternalTouchAdmissionTest, recoveryWaitObservesForeignLeaseRelease)
{
    auto lease = std::make_unique<CollaborationExternalTouchLease>();
    ASSERT_TRUE(lease->acquired());
    std::atomic<bool> acquired {false};
    AdmissionWaitProbe blocked;
    std::thread waiter([&] {
        AdmissionWaitProbe::armCurrentThread();
        RecoveryAdmission recovery;
        recovery.acquire();
        acquired.store(true);
    });
    struct JoinGuard
    {
        std::thread& thread;
        ~JoinGuard()
        {
            if (thread.joinable()) {
                thread.join();
            }
        }
    } joinGuard {waiter};
    EXPECT_TRUE(blocked.wait());
    EXPECT_FALSE(acquired.load());
    lease.reset();
    waiter.join();
    EXPECT_TRUE(acquired.load());
}

TEST(ExternalTouchAdmissionTest, activeRefreshDefersLeaseUntilRelease)
{
    std::atomic<int> retries {0};
    std::optional<LivePresentationRefreshScope> refresh(std::in_place);
    ASSERT_TRUE(refresh->acquired());
    CollaborationExternalTouchLease lease([&] { ++retries; });
    EXPECT_FALSE(lease.acquired());
    refresh.reset();
    EXPECT_EQ(retries.load(), 1);
}

TEST(ExternalTouchAdmissionTest, queuedRecoveryDefersLeaseUntilRelease)
{
    std::atomic<int> retries {0};
    std::optional<RecoveryAdmission> recovery(std::in_place);
    CollaborationExternalTouchLease lease([&] { ++retries; });
    EXPECT_FALSE(lease.acquired());
    recovery.reset();
    EXPECT_EQ(retries.load(), 1);
}

TEST(ExternalTouchAdmissionTest, recoveryServesQueuedReservationInOrder)
{
    std::optional<RecoveryAdmission> first(std::in_place);
    auto second = std::make_unique<RecoveryAdmission>();
    std::atomic<bool> secondAcquired {false};
    AdmissionWaitProbe blocked;
    std::thread waiter([&] {
        AdmissionWaitProbe::armCurrentThread();
        second->acquire();
        secondAcquired.store(true);
        second.reset();
    });
    struct JoinGuard
    {
        std::thread& thread;
        ~JoinGuard()
        {
            if (thread.joinable()) {
                thread.join();
            }
        }
    } joinGuard {waiter};
    EXPECT_TRUE(blocked.wait());
    EXPECT_FALSE(secondAcquired.load());
    first.reset();
    waiter.join();
    EXPECT_TRUE(secondAcquired.load());
}

TEST_F(DeferredExternalRecomputeTest, recoveryWaitObservesMutationTargetRelease)
{
    beginAtomicPresentationMutationTarget(*_source);
    std::atomic<bool> acquired {false};
    AdmissionWaitProbe blocked;
    std::thread waiter([&] {
        AdmissionWaitProbe::armCurrentThread();
        RecoveryAdmission recovery;
        recovery.acquire();
        acquired.store(true);
    });
    struct JoinGuard
    {
        std::thread& thread;
        ~JoinGuard()
        {
            if (thread.joinable()) {
                thread.join();
            }
        }
    } joinGuard {waiter};
    EXPECT_TRUE(blocked.wait());
    EXPECT_FALSE(acquired.load());
    endAtomicPresentationMutationTarget(*_source);
    waiter.join();
    EXPECT_TRUE(acquired.load());
}

TEST_F(DeferredExternalRecomputeTest, mutationTargetWaitReleasesGILForForeignLease)
{
    using namespace std::chrono_literals;
    auto lease = std::make_unique<CollaborationExternalTouchLease>();
    ASSERT_TRUE(lease->acquired());
    AdmissionWaitProbe blocked;
    std::promise<void> gilAcquired;
    auto acquired = gilAcquired.get_future();
    Base::PyGILStateLocker gil;
    Base::PyGILStateRelease release;
    std::thread target([&] {
        AdmissionWaitProbe::armCurrentThread();
        Base::PyGILStateLocker workerGil;
        beginAtomicPresentationMutationTarget(*_source);
        endAtomicPresentationMutationTarget(*_source);
    });
    const bool waiting = blocked.wait();
    std::thread contender([&] {
        Base::PyGILStateLocker workerGil;
        gilAcquired.set_value();
    });
    const bool acquiredBeforeRelease =
        acquired.wait_for(tests::scaledTimeout(5s)) == std::future_status::ready;
    lease.reset();
    target.join();
    contender.join();
    EXPECT_TRUE(waiting);
    EXPECT_TRUE(acquiredBeforeRelease);
    EXPECT_FALSE(_source->getMutationReadiness().poisoned);
}

TEST_F(DeferredExternalRecomputeTest, isolatedPlanFiltersSingleSubLinksByVisibilityAndDocument)
{
    auto* prerequisite = _driven->addObject<FeatureTest>("LocalPrerequisite");
    auto* hiddenTarget = _driven->addObject<FeatureTest>("HiddenTarget");
    auto* consumer = _driven->addObject<FeatureTest>("SubConsumer");
    ASSERT_TRUE(prerequisite && hiddenTarget && consumer);
    auto* local = dynamic_cast<PropertyXLinkSub*>(
        consumer->addDynamicProperty("App::PropertyXLinkSub", "LocalSub"));
    auto* external = dynamic_cast<PropertyXLinkSub*>(
        consumer->addDynamicProperty("App::PropertyXLinkSub", "ExternalSub"));
    auto* hidden = dynamic_cast<PropertyXLinkSubHidden*>(
        consumer->addDynamicProperty("App::PropertyXLinkSubHidden", "HiddenSub"));
    ASSERT_TRUE(local && external && hidden);
    local->setValue(prerequisite, "Face1");
    external->setValue(_sourceObject, "Face2");
    hidden->setValue(hiddenTarget, "Face3");

    ScopedRecomputeMode mode;
    for (bool fineGrained : {false, true}) {
        SCOPED_TRACE(fineGrained);
        mode.set(fineGrained);
        const auto plan = Internal::makeGenericIsolatedRecomputeRequest(
            *_driven, {consumer, hiddenTarget, prerequisite}, "single sublink plan", "plan:");
        const auto node = std::ranges::find(plan.features, "SubConsumer",
                                            &DocumentRecomputeFeatureRequest::featureId);
        ASSERT_NE(node, plan.features.end());
        EXPECT_EQ(node->dependencies, (std::vector<std::string> {"LocalPrerequisite"}));
        EXPECT_EQ(local->getValue(), prerequisite);
        EXPECT_EQ(external->getValue(), _sourceObject);
        EXPECT_EQ(hidden->getValue(), hiddenTarget);
    }
}

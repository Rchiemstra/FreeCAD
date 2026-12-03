// SPDX-License-Identifier: LGPL-2.1-or-later

#include <gtest/gtest.h>

#include <Base/Exception.h>
#include <Base/Interpreter.h>
#include <Base/Parameter.h>

#include "App/Application.h"
#include "App/CollaborativeOperationRegistry.h"
#include "App/Document.h"
#include "App/DocumentCollaborationService.h"
#include "App/DocumentCommitCoordinator.h"
#include "App/DocumentExecutionLane.h"
#include "App/DocumentObject.h"
#include "App/DocumentObjectGroup.h"
#include "App/DocumentWouldBlock.h"
#include "App/FeatureTest.h"
#include "App/Expression.h"
#include "App/MutationClassification.h"
#include "App/PropertyLinks.h"
#include "App/PropertyUnits.h"
#include "App/RecomputeHandle.h"
#include "App/RecoverySnapshot.h"
#include "App/private/CollaborativeOperationRegistryInternal.h"
#include "App/private/DocumentP.h"
#include "App/private/PreparedLabelReferenceUpdates.h"
#include <src/App/InitApplication.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <filesystem>
#include <future>
#include <iostream>
#include <memory>
#include <mutex>
#include <new>
#include <stdexcept>
#include <stop_token>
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

class LabelReferenceUpdatesTestAccess
{
public:
    static void finalization(void (*hook)(Document&))
    { PreparedLabelReferenceUpdates::finalizationTestHook.store(hook); }
    static void rewrite(void (*hook)())
    { PreparedLabelReferenceUpdates::rewriteTestHook.store(hook); }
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

    static std::unique_ptr<CollaborationPreparedMutationTargetScope> holdPreparedMutationTarget(
        Document& document
    )
    {
        DocumentCommitCoordinator coordinator(document);
        return coordinator.acquireCompatibilityMutationTarget();
    }
};

class DocumentCollaborationServiceTestAccess
{
public:
    using Hook = void (*)();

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

    static void setPostAccessDrainHook(Hook hook)
    {
        Application::_postCollaborationAccessDrainTestHook.store(
            hook, std::memory_order_release);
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

#if defined(FREECAD_DOCUMENTFILEWRITER_TEST_API)
    static void failNextLifecycleOwnerInsert(bool fail)
    {
        DocumentCollaborationService::_failNextLifecycleOwnerInsertForTesting.store(fail);
    }

    static std::shared_ptr<CollaborationServiceLifetimeGate> lifetimeGate(
        const DocumentCollaborationService& service)
    {
        return service.lifetimeGate();
    }

    static std::size_t activeAccesses(const DocumentCollaborationService& service)
    {
        const auto gate = lifetimeGate(service);
        if (!gate) {
            return 0;
        }
        std::lock_guard lock(gate->mutex);
        return gate->activeAccesses;
    }
#endif
};

class DocumentStructuralCompatibilityTestAccess
{
public:
    static bool commitCoordinatorTransaction(Document& document)
    {
        return document.commitCollaborationCommitTransaction(true);
    }

    static void runDeferredExternalRecomputeBarrier(
        Document& document,
        DocumentObject& settledObject,
        const std::function<void()>& beforeFinish)
    {
        onOwner(document, [&] {
            document.beginCollaborationCommitNotificationBarrier();
            document.settleRecomputedFeature(settledObject);
            if (beforeFinish) {
                beforeFinish();
            }
            document.finishCollaborationCommitNotificationBarrier(true);
            return true;
        });
    }

    static std::recursive_mutex& commitMutex(Document& document) noexcept
    {
        return document.collaborationCommitMutex();
    }

    static void setExternalDependentCaptureHook(std::function<void()> hook)
    {
        Document::setExternalDependentCaptureHookForTesting(std::move(hook));
    }

    static void setRecomputeTeardownAdmissionHook(std::function<void()> hook)
    {
        Document::setRecomputeTeardownAdmissionHookForTesting(std::move(hook));
    }

    static void setStableCloseWaitHook(std::function<void()> hook)
    {
        Document::setStableCloseWaitHookForTesting(std::move(hook));
    }

    static void setStableCloseAfterWaitHook(std::function<void()> hook)
    {
        Document::setStableCloseAfterWaitHookForTesting(std::move(hook));
    }

    static void setProvisionalCloseSealHook(std::function<void()> hook)
    {
        Document::setProvisionalCloseSealHookForTesting(std::move(hook));
    }

    static void setDeferredExternalPoisonLockHook(std::function<void(Document&)> hook)
    {
        Document::setDeferredExternalPoisonLockHookForTesting(std::move(hook));
    }

    static void setDeferredObserverChainHook(std::function<void(std::weak_ptr<void>)> hook)
    {
        Document::setDeferredObserverChainHookForTesting(std::move(hook));
    }

    static void setDeferredObserverEnqueueHook(std::function<void()> hook)
    {
        Document::setDeferredObserverEnqueueHookForTesting(std::move(hook));
    }

    static void raiseStableNotification(const Document& document)
    {
        static_cast<void>(document.raiseCollaborationStableNotification());
    }

    static void dropStableNotification(const Document& document)
    {
        document.dropCollaborationStableNotification();
    }

    static void emitStable(const Document& document)
    {
        document.emitCollaborationBecameStable();
    }

    static void setStableNotificationDeferred(Document& document, const bool deferred)
    {
        document.d->collaborationRecomputeStableNotificationDeferred = deferred;
    }

    static void replayDeferredExternalTouchedObjects(
        Document& document,
        const std::vector<std::pair<long, DocumentObject*>>& touches
    )
    {
        const auto identity = GetApplication().collaborationRegistry().identity(document);
        if (!identity) {
            throw std::runtime_error("document has no collaboration identity");
        }
        document.replayDeferredExternalTouchedObjects(*identity, touches);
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
        return _changed.wait_for(lock, timeout, [&] { return _entered; });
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
        return _changed.wait_for(lock, timeout, [&] { return _entered >= _expected; });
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
        return _changed.wait_for(lock, timeout, [&] { return !_tasks.empty(); });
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
            if (!watchdogChanged.wait_for(lock, 20s, [&] { return done; })) std::_Exit(91);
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
        if (enteredFuture.wait_for(5s) != std::future_status::ready) std::_Exit(97);
        const std::string script = "import FreeCAD\nFreeCAD.closeDocument('" + _documentName + "')\n";
        auto closing = std::async(std::launch::async, [&] {
            Base::PyGILStateLocker gil;
            try { Base::Interpreter().runString(script.c_str()); return true; }
            catch (...) { return false; }
        });
        if (!markedClosing.waitUntilEntered(5s)) std::_Exit(98);
        requestPython.set_value();
        markedClosing.release();
        if (closing.wait_for(5s) != std::future_status::ready || !closing.get()) std::_Exit(99);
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

    const bool statusReady =
        status.wait_for(std::chrono::seconds(2)) == std::future_status::ready;
    const bool cancellationReady =
        cancellation.wait_for(std::chrono::seconds(2)) == std::future_status::ready;
    afterDrain.release();
    Internal::DocumentCollaborationServiceTestAccess::setPostAccessDrainHook(nullptr);

    EXPECT_TRUE(drained);
    EXPECT_TRUE(statusReady);
    EXPECT_TRUE(cancellationReady);
    if (statusReady) {
        EXPECT_FALSE(status.get().has_value());
    }
    if (cancellationReady) {
        EXPECT_FALSE(cancellation.get());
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
        : _state(std::make_shared<State>(waitTimeout))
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
        return _state->changed.wait_for(lock, timeout, [&] { return _state->entered; });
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

[[nodiscard]] IsolatedSubprocessResult runIsolatedSubprocess(
    const std::string& testFilter,
    const std::string& modeValue,
    const std::chrono::milliseconds timeout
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
    char* argv[] = {exePath.data(), filterArg.data(), colorArg.data(), nullptr};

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

    const auto deadline = std::chrono::steady_clock::now() + timeout;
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
    const std::chrono::milliseconds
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
                                  << timeout.count() << " ms:\n"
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
        &runIsolatedSubprocess,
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
    if (closeFuture.wait_for(timeout) != std::future_status::ready) {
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
        const auto closeStatus = close.wait_for(closeWaitTimeout);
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
        std::chrono::seconds(30)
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
            std::chrono::seconds(3)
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
            std::chrono::seconds(2)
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
            std::chrono::seconds(5)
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
    EXPECT_NE(result.message.find("has active work"), std::string::npos);
    EXPECT_EQ(_target->Label.getStrValue(), "Before");
    EXPECT_NE(dependent->getExpression(ObjectIdentifier::parse(dependent, "Float"))
                  .expression->toString().find("<<Before>>"), std::string::npos);
    EXPECT_EQ(dependent->String.getStrValue(), "Pending edit");
    EXPECT_EQ(foreign->getAvailableUndos(), undos);
    foreign->abortTransaction();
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
        documents.insert(documents.begin(), _document);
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
        for (std::size_t i = 1; i < documents.size(); ++i) {
            App::GetApplication().closeDocument(documents[i]->getName());
        }
        DocumentCollaborationServiceTest::TearDown();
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
}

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

    void TearDown() override
    {
        App::Internal::LabelReferenceUpdatesTestAccess::finalization(nullptr);
        App::Internal::DocumentCollaborationServiceTestAccess::setPostMarkClosingHook(nullptr);
        App::Internal::DocumentCollaborationServiceTestAccess::setPostAccessDrainHook(nullptr);
        App::Internal::DocumentStructuralCompatibilityTestAccess::setExternalDependentCaptureHook(
            nullptr
        );
        App::Internal::DocumentStructuralCompatibilityTestAccess::setRecomputeTeardownAdmissionHook(
            nullptr
        );
        App::Internal::DocumentStructuralCompatibilityTestAccess::setStableCloseWaitHook(nullptr);
        App::Internal::DocumentStructuralCompatibilityTestAccess::setStableCloseAfterWaitHook(
            nullptr);
        App::Internal::DocumentStructuralCompatibilityTestAccess::setProvisionalCloseSealHook(
            nullptr);
        App::Internal::DocumentStructuralCompatibilityTestAccess::setDeferredExternalPoisonLockHook(
            nullptr);
        App::Internal::DocumentStructuralCompatibilityTestAccess::setDeferredObserverChainHook(
            nullptr);
        App::Internal::DocumentStructuralCompatibilityTestAccess::setDeferredObserverEnqueueHook(
            nullptr);
        setProvisionalApplicationCloseClaimHookForTesting(nullptr);
        setProvisionalCloseDispatchQueuedHookForTesting(nullptr);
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
    std::atomic<int> touchCount {0};
    std::thread::id touchedThreadId {};
    bool closeAdmissionWasActive = false;
    bool recursiveCloseSucceeded = true;

    auto connection = _driven->signalTouchedObject.connect([&](const DocumentObject& object) {
        if (&object != _drivenObject) {
            return;
        }
        ++touchCount;
        touchedThreadId = std::this_thread::get_id();
        closeAdmissionWasActive = _driven->collaborationService().closeAdmissionActive();
        recursiveCloseSucceeded = GetApplication().closeDocument(_drivenName.c_str());
    });

    _sourceObject->Float.setValue(42.0);
    static_cast<void>(_source->recompute());
    connection.disconnect();

    EXPECT_EQ(touchCount.load(), 1);
    EXPECT_EQ(touchedThreadId, _driven->executionLane()->ownerThreadId());
    EXPECT_NE(touchedThreadId, _source->executionLane()->ownerThreadId());
    EXPECT_TRUE(closeAdmissionWasActive);
    EXPECT_FALSE(recursiveCloseSucceeded);
    ASSERT_NE(GetApplication().getDocument(_drivenName.c_str()), nullptr);
    EXPECT_TRUE(_drivenObject->isTouched());
    EXPECT_FALSE(_source->getMutationReadiness().poisoned);
    EXPECT_FALSE(_driven->getMutationReadiness().poisoned);
}

TEST_F(DeferredExternalRecomputeTest, staleForeignEpochSkipsExternalRecompute)
{
    static Document* targetSource = nullptr;
    static Document* targetDriven = nullptr;
    static std::atomic<bool> epochAdvanced {false};
    targetSource = _source;
    targetDriven = _driven;
    epochAdvanced.store(false);

    std::atomic<int> touchCount {0};
    auto connection = _driven->signalTouchedObject.connect([&](const DocumentObject& object) {
        if (&object == _drivenObject) {
            ++touchCount;
        }
    });

    App::Internal::LabelReferenceUpdatesTestAccess::finalization([](Document& doc) {
        if (&doc == targetSource && !epochAdvanced.exchange(true)) {
            RecoverySnapshotSaveOptions options;
            static_cast<void>(GetApplication().advanceDocumentCollaborationEpoch(
                *targetDriven, options, "stale epoch external recompute test"));
        }
    });

    _sourceObject->Float.setValue(77.0);
    static_cast<void>(_source->recompute());
    App::Internal::LabelReferenceUpdatesTestAccess::finalization(nullptr);
    connection.disconnect();

    EXPECT_TRUE(epochAdvanced.load());
    EXPECT_EQ(touchCount.load(), 0);
    EXPECT_FALSE(_drivenObject->isTouched());
    EXPECT_FALSE(_source->getMutationReadiness().poisoned);
    EXPECT_FALSE(_driven->getMutationReadiness().poisoned);
}

TEST_F(DeferredExternalRecomputeTest, concurrentForeignCloseBeforeBarrierSkipsCleanly)
{
    std::atomic<bool> closedDriven {false};
    App::Internal::DocumentStructuralCompatibilityTestAccess::runDeferredExternalRecomputeBarrier(
        *_source,
        *_sourceObject,
        [&] {
            std::thread closer([&] {
                closedDriven.store(GetApplication().closeDocument(_drivenName.c_str()));
            });
            closer.join();
        });

    EXPECT_TRUE(closedDriven.load());
    EXPECT_EQ(GetApplication().getDocument(_drivenName.c_str()), nullptr);
    EXPECT_FALSE(_source->getMutationReadiness().poisoned);
    EXPECT_FALSE(_sourceObject->isTouched());
}

TEST_F(DeferredExternalRecomputeTest, concurrentForeignCloseMidBarrierSkipsClosedSiblingCleanly)
{
    const std::string secondName = GetApplication().getUniqueDocumentName("ExtRecomputeDriven2");
    auto* secondDoc = GetApplication().newDocument(secondName.c_str(), "Driven2");
    ASSERT_NE(secondDoc, nullptr);
    auto* secondObj = secondDoc->addObject<FeatureTest>("DrivenObj2");
    ASSERT_NE(secondObj, nullptr);
    secondObj->Float.setValue(12.0);
    ASSERT_TRUE(secondDoc->saveAs((_directory / "driven2.FCStd").string().c_str()));
    const std::string expression =
        _sourceName + "#" + _sourceObject->getNameInDocument() + ".Float";
    secondObj->setExpression(
        ObjectIdentifier(secondObj->Float),
        std::shared_ptr<Expression>(Expression::parse(secondObj, expression)));
    static_cast<void>(_source->recompute());
    static_cast<void>(secondDoc->recompute());
    ASSERT_FALSE(_drivenObject->isTouched());
    ASSERT_FALSE(secondObj->isTouched());

    std::atomic<bool> closedSibling {false};
    std::atomic<int> firstTouches {0};
    std::atomic<int> secondTouches {0};
    auto conn1 = _driven->signalTouchedObject.connect([&](const DocumentObject& obj) {
        if (&obj != _drivenObject) {
            return;
        }
        ++firstTouches;
        if (!closedSibling.exchange(true)) {
            std::thread closer([&] {
                EXPECT_TRUE(GetApplication().closeDocument(secondName.c_str()));
            });
            closer.join();
        }
    });
    auto conn2 = secondDoc->signalTouchedObject.connect([&](const DocumentObject& obj) {
        if (&obj != secondObj) {
            return;
        }
        ++secondTouches;
        if (!closedSibling.exchange(true)) {
            std::thread closer([&] {
                EXPECT_TRUE(GetApplication().closeDocument(_drivenName.c_str()));
            });
            closer.join();
        }
    });

    _sourceObject->Float.setValue(93.0);
    static_cast<void>(_source->recompute());
    conn1.disconnect();
    conn2.disconnect();

    EXPECT_TRUE(closedSibling.load());
    EXPECT_EQ(firstTouches.load() + secondTouches.load(), 1);
    EXPECT_FALSE(_source->getMutationReadiness().poisoned);
    EXPECT_FALSE(_sourceObject->isTouched());
    if (GetApplication().getDocument(secondName.c_str())) {
        GetApplication().closeDocument(secondName.c_str());
    }
}

TEST_F(DeferredExternalRecomputeTest, concurrentForeignCloseWaitsForPinnedExternalRecompute)
{
    static std::mutex hookMutex;
    static std::condition_variable hookCv;
    static bool markedClosing = false;
    static std::atomic<bool> observerActive {false};
    static std::atomic<bool> drainedWhileObserverActive {false};
    {
        std::lock_guard lock(hookMutex);
        markedClosing = false;
    }
    observerActive.store(false);
    drainedWhileObserverActive.store(false);

    std::mutex startMutex;
    std::condition_variable startCv;
    bool startClose = false;
    std::atomic<bool> closerResult {false};
    std::atomic<bool> closeAdmissionSeen {false};

    App::Internal::DocumentCollaborationServiceTestAccess::setPostMarkClosingHook([]() {
        {
            std::lock_guard lock(hookMutex);
            markedClosing = true;
        }
        hookCv.notify_all();
    });
    App::Internal::DocumentCollaborationServiceTestAccess::setPostAccessDrainHook([]() {
        if (observerActive.load(std::memory_order_acquire)) {
            drainedWhileObserverActive.store(true, std::memory_order_release);
            // Wait for the observer to finish before delDoc.reset() so an unfixed
            // build fails the assertion cleanly instead of crashing mid-stack.
            std::unique_lock lock(hookMutex);
            hookCv.wait_for(lock, std::chrono::seconds(5), [] {
                return !observerActive.load(std::memory_order_acquire);
            });
        }
    });

    std::thread closer([&] {
        {
            std::unique_lock lock(startMutex);
            startCv.wait(lock, [&] { return startClose; });
        }
        closerResult.store(GetApplication().closeDocument(_drivenName.c_str()));
    });

    auto connection = _driven->signalTouchedObject.connect([&](const DocumentObject& object) {
        if (&object != _drivenObject) {
            return;
        }
        closeAdmissionSeen.store(_driven->collaborationService().closeAdmissionActive());
        observerActive.store(true, std::memory_order_release);
        {
            std::lock_guard lock(startMutex);
            startClose = true;
        }
        startCv.notify_one();
        {
            std::unique_lock lock(hookMutex);
            hookCv.wait_for(lock, std::chrono::seconds(5), [] { return markedClosing; });
        }
        observerActive.store(false, std::memory_order_release);
        hookCv.notify_all();
    });

    _sourceObject->Float.setValue(55.0);
    static_cast<void>(_source->recompute());
    {
        // The touch signal starts close. Do not close first: that destroys the
        // target before the observer can see the pin.
        std::unique_lock lock(startMutex);
        if (!startCv.wait_for(lock, std::chrono::seconds(5), [&] { return startClose; })) {
            startClose = true;
        }
    }
    startCv.notify_one();
    closer.join();
    connection.disconnect();

    EXPECT_TRUE(closeAdmissionSeen.load());
    EXPECT_FALSE(drainedWhileObserverActive.load());
    EXPECT_TRUE(closerResult.load());
    EXPECT_EQ(GetApplication().getDocument(_drivenName.c_str()), nullptr);
    EXPECT_FALSE(_source->getMutationReadiness().poisoned);
}

TEST_F(DeferredExternalRecomputeTest, peerTeardownGuardDefersForeignCloseUntilGuardDrops)
{
    // Recompute teardown raises the stable-notification guard on every open
    // document. Close used to fail immediately in that window, so a touch
    // observer that closed the foreign document lost the race. Close from
    // another thread must wait until the guard drops, then finish.
    std::mutex mutex;
    std::condition_variable cv;
    bool closeWaiting = false;
    bool sawCloseWait = false;
    std::atomic<bool> closeResult {false};
    std::thread closer;
    struct JoinCloser
    {
        std::thread* worker {nullptr};
        ~JoinCloser()
        {
            if (worker && worker->joinable()) {
                worker->join();
            }
        }
    } joinCloser {&closer};

    App::Internal::DocumentStructuralCompatibilityTestAccess::setStableCloseWaitHook([&] {
        std::lock_guard lock(mutex);
        closeWaiting = true;
        cv.notify_all();
    });
    App::Internal::DocumentStructuralCompatibilityTestAccess::setRecomputeTeardownAdmissionHook(
        [&] {
            App::Internal::DocumentStructuralCompatibilityTestAccess::
                setRecomputeTeardownAdmissionHook(nullptr);
            closer = std::thread([&] {
                closeResult.store(GetApplication().closeDocument(_drivenName.c_str()));
            });
            std::unique_lock lock(mutex);
            sawCloseWait = cv.wait_for(lock, std::chrono::seconds(5), [&] {
                return closeWaiting;
            });
        }
    );

    _sourceObject->Float.setValue(56.0);
    static_cast<void>(_source->recompute());
    App::Internal::DocumentStructuralCompatibilityTestAccess::setStableCloseWaitHook(nullptr);
    App::Internal::DocumentStructuralCompatibilityTestAccess::setRecomputeTeardownAdmissionHook(
        nullptr
    );

    EXPECT_TRUE(sawCloseWait);
    if (closer.joinable()) {
        closer.join();
    }
    joinCloser.worker = nullptr;
    EXPECT_TRUE(closeResult.load());
    EXPECT_EQ(GetApplication().getDocument(_drivenName.c_str()), nullptr);
    EXPECT_FALSE(_source->getMutationReadiness().poisoned);
}

TEST_F(DeferredExternalRecomputeTest, crossLinkedLanesCommitConcurrentlyWithoutDeadlock)
{
    auto* sourceInDriven = _driven->addObject<FeatureTest>("SourceInDriven");
    auto* drivenInSource = _source->addObject<FeatureTest>("DrivenInSource");
    ASSERT_NE(sourceInDriven, nullptr);
    ASSERT_NE(drivenInSource, nullptr);
    sourceInDriven->Float.setValue(11.0);
    drivenInSource->Float.setValue(20.0);

    const std::string reverseExpr =
        _drivenName + "#" + sourceInDriven->getNameInDocument() + ".Float";
    drivenInSource->setExpression(
        ObjectIdentifier(drivenInSource->Float),
        std::shared_ptr<Expression>(Expression::parse(drivenInSource, reverseExpr)));
    static_cast<void>(_driven->recompute());
    static_cast<void>(_source->recompute());
    ASSERT_FALSE(_drivenObject->isTouched());
    ASSERT_FALSE(drivenInSource->isTouched());

    std::mutex rendezvousMutex;
    std::condition_variable rendezvousCv;
    int arrived = 0;
    bool bothArrived = false;
    const auto rendezvous = [&]() {
        std::unique_lock lock(rendezvousMutex);
        ++arrived;
        if (arrived >= 2) {
            bothArrived = true;
            rendezvousCv.notify_all();
        }
        else {
            rendezvousCv.wait_for(lock, std::chrono::seconds(5), [&] { return arrived >= 2; });
        }
    };

    std::atomic<std::thread::id> touchedThreadInDriven {};
    std::atomic<std::thread::id> touchedThreadInSource {};
    auto connDriven = _driven->signalTouchedObject.connect([&](const DocumentObject& obj) {
        if (&obj == _drivenObject) {
            touchedThreadInDriven.store(std::this_thread::get_id());
        }
    });
    auto connSource = _source->signalTouchedObject.connect([&](const DocumentObject& obj) {
        if (&obj == drivenInSource) {
            touchedThreadInSource.store(std::this_thread::get_id());
        }
    });

    _sourceObject->Float.setValue(101.0);
    sourceInDriven->Float.setValue(202.0);

    std::thread threadA([&] {
        App::Internal::DocumentStructuralCompatibilityTestAccess::
            runDeferredExternalRecomputeBarrier(*_source, *_sourceObject, rendezvous);
    });
    std::thread threadB([&] {
        App::Internal::DocumentStructuralCompatibilityTestAccess::
            runDeferredExternalRecomputeBarrier(*_driven, *sourceInDriven, rendezvous);
    });
    threadA.join();
    threadB.join();

    // Drain both owner lanes so asynchronously posted external recomputes complete.
    ASSERT_TRUE(_source->collaborationService().runOnOwnerThread([] { return true; }));
    ASSERT_TRUE(_driven->collaborationService().runOnOwnerThread([] { return true; }));

    connDriven.disconnect();
    connSource.disconnect();

    EXPECT_TRUE(bothArrived);
    EXPECT_TRUE(_drivenObject->isTouched());
    EXPECT_TRUE(drivenInSource->isTouched());
    EXPECT_EQ(touchedThreadInDriven.load(), _driven->executionLane()->ownerThreadId());
    EXPECT_EQ(touchedThreadInSource.load(), _source->executionLane()->ownerThreadId());
    EXPECT_FALSE(_source->getMutationReadiness().poisoned);
    EXPECT_FALSE(_driven->getMutationReadiness().poisoned);
}

TEST_F(DeferredExternalRecomputeTest,
       busyForeignLaneDefersWithoutBlockingSourceAndDrainsOnOwnerThread)
{
    std::mutex busyMutex;
    std::condition_variable busyCv;
    bool busyEntered = false;
    bool releaseBusy = false;

    auto busyFuture = _driven->executionLane()->postToOwner([&]() {
        std::unique_lock lock(busyMutex);
        busyEntered = true;
        busyCv.notify_all();
        busyCv.wait_for(lock, std::chrono::seconds(5), [&] { return releaseBusy; });
    });

    {
        std::unique_lock lock(busyMutex);
        ASSERT_TRUE(busyCv.wait_for(lock, std::chrono::seconds(5), [&] { return busyEntered; }));
    }

    std::mutex touchMutex;
    std::condition_variable touchCv;
    bool touched = false;
    std::thread::id touchedThreadId {};
    auto connection = _driven->signalTouchedObject.connect([&](const DocumentObject& obj) {
        if (&obj == _drivenObject) {
            {
                std::lock_guard lock(touchMutex);
                touched = true;
                touchedThreadId = std::this_thread::get_id();
            }
            touchCv.notify_all();
        }
    });

    _sourceObject->Float.setValue(88.0);
    // Source recompute must return without waiting for the busy foreign lane.
    static_cast<void>(_source->recompute());

    {
        std::lock_guard lock(busyMutex);
        EXPECT_FALSE(releaseBusy);
        releaseBusy = true;
    }
    busyCv.notify_all();
    busyFuture.get();

    {
        std::unique_lock lock(touchMutex);
        ASSERT_TRUE(touchCv.wait_for(lock, std::chrono::seconds(5), [&] { return touched; }));
    }
    connection.disconnect();

    EXPECT_EQ(touchedThreadId, _driven->executionLane()->ownerThreadId());
    EXPECT_TRUE(_drivenObject->isTouched());
    EXPECT_FALSE(_source->getMutationReadiness().poisoned);
    EXPECT_FALSE(_driven->getMutationReadiness().poisoned);
}

TEST_F(DeferredExternalRecomputeTest, throwingForeignTouchObserverPoisonsBothDocumentsSafely)
{
    std::atomic<std::thread::id> observerThreadId {};
    auto connection = _driven->signalTouchedObject.connect([&](const DocumentObject& obj) {
        if (&obj == _drivenObject) {
            observerThreadId.store(std::this_thread::get_id());
            throw std::runtime_error("injected foreign touch failure");
        }
    });

    _sourceObject->Float.setValue(64.0);
    EXPECT_NO_THROW(static_cast<void>(_source->recompute()));
    // Observer delivery is queued behind the mutation the commit waited for.
    ASSERT_TRUE(_driven->collaborationService().runOnOwnerThread([] { return true; }));
    ASSERT_TRUE(_source->collaborationService().runOnOwnerThread([] { return true; }));
    connection.disconnect();

    EXPECT_EQ(observerThreadId.load(), _driven->executionLane()->ownerThreadId());
    EXPECT_TRUE(_source->getMutationReadiness().poisoned);
    EXPECT_TRUE(_driven->getMutationReadiness().poisoned);
}

TEST_F(DeferredExternalRecomputeTest,
       throwingForeignTouchObserverOnBusyLanePoisonsBothDocumentsAsynchronously)
{
    std::mutex busyMutex;
    std::condition_variable busyCv;
    bool busyEntered = false;
    bool releaseBusy = false;

    auto busyFuture = _driven->executionLane()->postToOwner([&]() {
        std::unique_lock lock(busyMutex);
        busyEntered = true;
        busyCv.notify_all();
        busyCv.wait_for(lock, std::chrono::seconds(5), [&] { return releaseBusy; });
    });
    {
        std::unique_lock lock(busyMutex);
        ASSERT_TRUE(busyCv.wait_for(lock, std::chrono::seconds(5), [&] { return busyEntered; }));
    }

    std::atomic<bool> observerRan {false};
    auto connection = _driven->signalTouchedObject.connect([&](const DocumentObject& obj) {
        if (&obj == _drivenObject) {
            observerRan.store(true);
            throw std::runtime_error("injected async foreign touch failure");
        }
    });

    _sourceObject->Float.setValue(65.0);
    EXPECT_NO_THROW(static_cast<void>(_source->recompute()));

    {
        std::lock_guard lock(busyMutex);
        releaseBusy = true;
    }
    busyCv.notify_all();
    busyFuture.get();

    // Drain foreign lane (executes deferred touch + posts source poison), then drain source lane.
    ASSERT_TRUE(_driven->collaborationService().runOnOwnerThread([] { return true; }));
    ASSERT_TRUE(_source->collaborationService().runOnOwnerThread([] { return true; }));
    connection.disconnect();

    EXPECT_TRUE(observerRan.load());
    EXPECT_TRUE(_driven->getMutationReadiness().poisoned);
    EXPECT_TRUE(_source->getMutationReadiness().poisoned);
}

TEST_F(DeferredExternalRecomputeTest, removedForeignObjectBeforeBarrierSkipsCleanly)
{
    std::atomic<int> touchCount {0};
    auto connection = _driven->signalTouchedObject.connect([&](const DocumentObject&) {
        ++touchCount;
    });

    App::Internal::DocumentStructuralCompatibilityTestAccess::runDeferredExternalRecomputeBarrier(
        *_source,
        *_sourceObject,
        [&] {
            ASSERT_TRUE(_driven->collaborationService().runOnOwnerThread([&] {
                _driven->removeObject("DrivenObj");
                _driven->clearUndos();
                // Allocate a replacement object to ensure object-ID validation guards against ABA.
                auto* replacement = _driven->addObject<FeatureTest>("ReplacementObj");
                if (replacement) {
                    replacement->purgeTouched();
                }
                return true;
            }));
        });

    ASSERT_TRUE(_driven->collaborationService().runOnOwnerThread([] { return true; }));
    connection.disconnect();

    EXPECT_EQ(touchCount.load(), 0);
    EXPECT_EQ(_driven->getObject("DrivenObj"), nullptr);
    ASSERT_NE(_driven->getObject("ReplacementObj"), nullptr);
    EXPECT_FALSE(_driven->getObject("ReplacementObj")->isTouched());
    EXPECT_FALSE(_source->getMutationReadiness().poisoned);
    EXPECT_FALSE(_driven->getMutationReadiness().poisoned);
}

namespace
{

struct ForeignAdmissionObservation
{
    bool admissionAcquired {false};
    bool barrierCompleted {false};
    bool completedWithinBound {false};
    bool probeCompleted {false};
    std::size_t activeAccesses {0};
    int touchesDuringHold {0};
    int touchesAfterDrain {0};
    bool sourcePoisonedDuringHold {false};
    bool drivenPoisonedDuringHold {false};
    bool sourcePoisoned {false};
    bool drivenPoisoned {false};
    bool thirdPoisoned {false};
    DocumentRevision revisionBefore {0};
    DocumentRevision revisionAfter {0};
    std::thread::id touchThread {};
    std::thread::id drivenOwner {};
    std::string barrierError;
};

// Holds a prepared mutation target on \p third's owner thread across the source
// barrier. The previous admission wait poisoned both documents after 500 ms.
ForeignAdmissionObservation exerciseForeignAdmissionDeferral(
    Document& source,
    Document& driven,
    FeatureTest& sourceObject,
    FeatureTest& drivenObject
)
{
    ForeignAdmissionObservation observation;
    observation.drivenOwner = driven.executionLane()->ownerThreadId();
    const std::string thirdName = GetApplication().getUniqueDocumentName("ExtRecomputeAdmission");
    auto* third = GetApplication().newDocument(thirdName.c_str(), "Admission");
    if (!third || !third->executionLane()) {
        observation.barrierError = "failed to create the admission document";
        return observation;
    }
    if (third->executionLane()->ownerThreadId() == source.executionLane()->ownerThreadId()
        || third->executionLane()->ownerThreadId() == driven.executionLane()->ownerThreadId()) {
        GetApplication().closeDocument(thirdName.c_str());
        observation.barrierError = "admission document reused an owner thread";
        return observation;
    }

    struct Hold
    {
        Document* document {nullptr};
        std::mutex mutex;
        std::condition_variable cv;
        bool acquired {false};
        bool release {false};
        std::exception_ptr error;
        std::future<bool> task;
        std::chrono::steady_clock::time_point acquiredAt {};

        void arm()
        {
            task = document->executionLane()->postToOwner([this] {
                try {
                    auto scope
                        = App::Internal::DocumentCommitCoordinatorTestAccess::holdPreparedMutationTarget(
                            *document
                        );
                    {
                        std::lock_guard lock(mutex);
                        acquiredAt = std::chrono::steady_clock::now();
                        acquired = true;
                    }
                    cv.notify_all();
                    std::unique_lock lock(mutex);
                    cv.wait_for(lock, std::chrono::seconds(20), [this] { return release; });
                }
                catch (...) {
                    {
                        std::lock_guard lock(mutex);
                        error = std::current_exception();
                        acquired = true;
                        release = true;
                    }
                    cv.notify_all();
                }
                return true;
            });
        }

        void waitUntilAcquired()
        {
            std::unique_lock lock(mutex);
            if (!cv.wait_for(lock, std::chrono::seconds(5), [this] { return acquired; })) {
                throw std::runtime_error("timed out waiting for prepared mutation admission");
            }
            if (error) {
                std::rethrow_exception(error);
            }
        }

        void releaseAndJoin()
        {
            {
                std::lock_guard lock(mutex);
                release = true;
            }
            cv.notify_all();
            if (task.valid()) {
                task.get();
            }
        }

        ~Hold()
        {
            try {
                releaseAndJoin();
            }
            catch (...) {
            }
        }
    };

    Hold hold;
    hold.document = third;
    std::atomic<int> touches {0};
    std::thread::id touchThread {};
    std::mutex touchMutex;
    auto connection = driven.signalTouchedObject.connect([&](const DocumentObject& object) {
        if (&object != &drivenObject) {
            return;
        }
        ++touches;
        std::lock_guard lock(touchMutex);
        touchThread = std::this_thread::get_id();
    });

    const auto modelKey = DocumentRevisionKey::objectModel(drivenObject.getNameInDocument());
    observation.revisionBefore = driven.collaborationRevisions().current(modelKey);
    sourceObject.Float.setValue(42.0);

    std::mutex barrierMutex;
    std::condition_variable barrierCv;
    bool barrierFinished = false;
    std::exception_ptr barrierError;
    std::exception_ptr barrierErrorObserved;
    std::thread barrierThread;
    struct Cleanup
    {
        Hold* hold {nullptr};
        std::thread* barrierThread {nullptr};
        std::string thirdName;
        std::function<void()> disconnect;
        ~Cleanup()
        {
            if (hold) {
                try {
                    hold->releaseAndJoin();
                }
                catch (...) {
                }
            }
            if (barrierThread && barrierThread->joinable()) {
                barrierThread->join();
            }
            if (disconnect) {
                disconnect();
            }
            if (!thirdName.empty() && GetApplication().getDocument(thirdName.c_str())) {
                GetApplication().closeDocument(thirdName.c_str());
            }
        }
    } cleanup {&hold, &barrierThread, thirdName, [&connection] { connection.disconnect(); }};

    barrierThread = std::thread([&] {
        try {
            App::Internal::DocumentStructuralCompatibilityTestAccess::runDeferredExternalRecomputeBarrier(
                source,
                sourceObject,
                [&] {
                    hold.arm();
                    hold.waitUntilAcquired();
                }
            );
        }
        catch (...) {
            barrierError = std::current_exception();
        }
        {
            std::lock_guard lock(barrierMutex);
            barrierFinished = true;
        }
        barrierCv.notify_all();
    });

    constexpr auto hangBound = std::chrono::seconds(5);
    {
        std::unique_lock lock(barrierMutex);
        observation.completedWithinBound = barrierCv.wait_for(lock, hangBound, [&] {
            return barrierFinished;
        });
        observation.barrierCompleted = barrierFinished;
        if (observation.barrierCompleted) {
            barrierErrorObserved = barrierError;
        }
    }
    if (barrierErrorObserved) {
        try {
            std::rethrow_exception(barrierErrorObserved);
        }
        catch (const std::exception& exception) {
            observation.barrierError = exception.what();
        }
        catch (...) {
            observation.barrierError = "unknown barrier failure";
        }
    }
    else if (observation.barrierCompleted) {
        observation.admissionAcquired = true;
    }

    // The probe completing means the deferred touch returned and left the
    // target lane idle. Sample pins and touches only after that, still before
    // admission is released. hangBound only stops a stuck wait.
    if (observation.barrierCompleted) {
        try {
            auto probe = driven.executionLane()->postToOwner([] { return true; });
            observation.probeCompleted = probe.wait_for(hangBound) == std::future_status::ready;
            if (observation.probeCompleted) {
                static_cast<void>(probe.get());
            }
        }
        catch (const std::exception& exception) {
            observation.barrierError = exception.what();
        }
    }

    observation.touchesDuringHold = touches.load();
    observation.activeAccesses = App::Internal::DocumentCollaborationServiceTestAccess::activeAccesses(
        driven.collaborationService()
    );
    observation.sourcePoisonedDuringHold = source.getMutationReadiness().poisoned;
    observation.drivenPoisonedDuringHold = driven.getMutationReadiness().poisoned;

    cleanup.hold = nullptr;
    try {
        hold.releaseAndJoin();
    }
    catch (const std::exception& exception) {
        if (observation.barrierError.empty()) {
            observation.barrierError = exception.what();
        }
    }
    if (barrierThread.joinable()) {
        barrierThread.join();
    }
    cleanup.barrierThread = nullptr;

    static_cast<void>(driven.collaborationService().runOnOwnerThread([] { return true; }));
    static_cast<void>(source.collaborationService().runOnOwnerThread([] { return true; }));

    observation.touchesAfterDrain = touches.load();
    observation.revisionAfter = driven.collaborationRevisions().current(modelKey);
    {
        std::lock_guard lock(touchMutex);
        observation.touchThread = touchThread;
    }
    observation.sourcePoisoned = source.getMutationReadiness().poisoned;
    observation.drivenPoisoned = driven.getMutationReadiness().poisoned;
    if (auto* liveThird = GetApplication().getDocument(thirdName.c_str())) {
        observation.thirdPoisoned = liveThird->getMutationReadiness().poisoned;
    }
    return observation;
}

}  // namespace

TEST_F(DeferredExternalRecomputeTest, foreignAdmissionDeferralReleasesPin)
{
    const auto observation
        = exerciseForeignAdmissionDeferral(*_source, *_driven, *_sourceObject, *_drivenObject);

    ASSERT_TRUE(observation.barrierError.empty()) << observation.barrierError;
    ASSERT_TRUE(observation.barrierCompleted);
    EXPECT_TRUE(observation.completedWithinBound);
    EXPECT_TRUE(observation.probeCompleted);
    EXPECT_EQ(observation.activeAccesses, 0u);
    EXPECT_EQ(observation.touchesDuringHold, 0);
    EXPECT_FALSE(observation.sourcePoisonedDuringHold);
    EXPECT_FALSE(observation.drivenPoisonedDuringHold);
    EXPECT_EQ(observation.touchesAfterDrain, 1);
    EXPECT_GT(observation.revisionAfter, observation.revisionBefore);
    EXPECT_EQ(observation.touchThread, observation.drivenOwner);
    EXPECT_FALSE(observation.sourcePoisoned);
    EXPECT_FALSE(observation.drivenPoisoned);
    EXPECT_FALSE(observation.thirdPoisoned);
}

TEST_F(DeferredExternalRecomputeTest, foreignAdmissionDefersWithoutPoisoning)
{
    const auto observation
        = exerciseForeignAdmissionDeferral(*_source, *_driven, *_sourceObject, *_drivenObject);

    ASSERT_TRUE(observation.barrierError.empty()) << observation.barrierError;
    ASSERT_TRUE(observation.barrierCompleted);
    ASSERT_TRUE(observation.admissionAcquired);
    EXPECT_TRUE(observation.probeCompleted);
    EXPECT_EQ(observation.touchesDuringHold, 0);
    EXPECT_EQ(observation.activeAccesses, 0u);
    EXPECT_FALSE(observation.sourcePoisonedDuringHold);
    EXPECT_FALSE(observation.drivenPoisonedDuringHold);
    EXPECT_EQ(observation.touchesAfterDrain, 1);
    EXPECT_GT(observation.revisionAfter, observation.revisionBefore);
    EXPECT_EQ(observation.touchThread, observation.drivenOwner);
    EXPECT_FALSE(observation.sourcePoisoned);
    EXPECT_FALSE(observation.drivenPoisoned);
    EXPECT_FALSE(observation.thirdPoisoned);
}

TEST_F(DeferredExternalRecomputeTest, unlockedBarrierSerializesSourcePoison)
{
    std::mutex mutex;
    std::condition_variable cv;
    bool poisonLockReached = false;
    std::unique_lock<std::recursive_mutex> sourceLock;
    std::thread barrierThread;
    // The touch signal is delivered before the barrier returns. Hold the source
    // commit lock across that delivery so source poison blocks in its lock
    // instead of landing before the test can observe it.
    auto connection = _driven->signalTouchedObject.connect([&](const DocumentObject& object) {
        if (&object != _drivenObject) {
            return;
        }
        throw std::runtime_error("latched foreign touch failure");
    });
    struct Cleanup
    {
        std::unique_lock<std::recursive_mutex>* sourceLock {nullptr};
        std::thread* barrierThread {nullptr};
        std::function<void()> disconnect;
        ~Cleanup()
        {
            if (sourceLock && sourceLock->owns_lock()) {
                sourceLock->unlock();
            }
            if (barrierThread && barrierThread->joinable()) {
                barrierThread->join();
            }
            if (disconnect) {
                disconnect();
            }
        }
    } cleanup {&sourceLock, &barrierThread, [&connection] {
                   connection.disconnect();
               }};

    _sourceObject->Float.setValue(70.0);
    sourceLock = std::unique_lock<std::recursive_mutex>(
        App::Internal::DocumentStructuralCompatibilityTestAccess::commitMutex(*_source)
    );
    App::Internal::DocumentStructuralCompatibilityTestAccess::setDeferredExternalPoisonLockHook(
        [&](Document& document) {
            if (&document != _source) {
                return;
            }
            std::lock_guard lock(mutex);
            poisonLockReached = true;
            cv.notify_all();
        });
    barrierThread = std::thread([&] {
        App::Internal::DocumentStructuralCompatibilityTestAccess::runDeferredExternalRecomputeBarrier(
            *_source,
            *_sourceObject,
            nullptr
        );
    });
    {
        std::unique_lock lock(mutex);
        ASSERT_TRUE(cv.wait_for(lock, std::chrono::seconds(5), [&] {
            return poisonLockReached;
        }));
    }
    EXPECT_FALSE(_source->getMutationReadiness().poisoned);
    sourceLock.unlock();
    App::Internal::DocumentStructuralCompatibilityTestAccess::setDeferredExternalPoisonLockHook(
        nullptr);
    if (barrierThread.joinable()) {
        barrierThread.join();
    }
    cleanup.barrierThread = nullptr;
    // Driven poison is inline on the touch thread. Source poison was blocked
    // on the commit lock, so drain the driven lane first, then the source.
    ASSERT_TRUE(_driven->collaborationService().runOnOwnerThread([] { return true; }));
    ASSERT_TRUE(_source->collaborationService().runOnOwnerThread([] { return true; }));

    EXPECT_TRUE(_source->getMutationReadiness().poisoned);
    EXPECT_TRUE(_driven->getMutationReadiness().poisoned);
}

TEST_F(DeferredExternalRecomputeTest, replaySkipsRemovedTouch)
{
    DocumentObject* first = nullptr;
    DocumentObject* second = nullptr;
    struct Cleanup
    {
        Document* document {nullptr};
        fastsignals::scoped_connection connection;
        ~Cleanup()
        {
            connection.disconnect();
            if (!document || !GetApplication().getDocument(document->getName())) {
                return;
            }
            if (!document->hasPendingTransaction()) {
                return;
            }
            try {
                static_cast<void>(document->collaborationService().runOnOwnerThread([&] {
                    document->abortTransaction();
                    return true;
                }));
            }
            catch (...) {
            }
        }
    } cleanup {_driven};

    ASSERT_TRUE(_driven->collaborationService().runOnOwnerThread([&] {
        _driven->openTransaction("replay-touch");
        first = _driven->addObject<FeatureTest>("ReplayFirst");
        second = _driven->addObject<FeatureTest>("ReplaySecond");
        if (first) {
            first->purgeTouched();
        }
        if (second) {
            second->purgeTouched();
        }
        return first && second;
    }));
    ASSERT_NE(first, nullptr);
    ASSERT_NE(second, nullptr);

    int firstDeliveries = 0;
    int secondDeliveries = 0;
    cleanup.connection = _driven->signalTouchedObject.connect([&](const DocumentObject& object) {
        if (&object == first) {
            ++firstDeliveries;
            _driven->removeObject("ReplaySecond");
        }
        else if (&object == second) {
            ++secondDeliveries;
        }
    });

    const std::vector<std::pair<long, DocumentObject*>> touches {
        {first->getID(), first},
        {second->getID(), second},
    };
    ASSERT_TRUE(_driven->collaborationService().runOnOwnerThread([&] {
        App::Internal::DocumentStructuralCompatibilityTestAccess::replayDeferredExternalTouchedObjects(
            *_driven,
            touches
        );
        return true;
    }));

    EXPECT_EQ(firstDeliveries, 1);
    EXPECT_EQ(secondDeliveries, 0);
    EXPECT_EQ(_driven->getObject("ReplaySecond"), nullptr);
    EXPECT_NE(_driven->getObject("ReplayFirst"), nullptr);
}

TEST_F(DeferredExternalRecomputeTest, headlessObserverBeginEditSessionCompletesWithCommit)
{
    std::mutex mutex;
    std::condition_variable cv;
    bool commitFinished = false;
    bool callbackFinished = false;
    std::string commitError;
    std::string callbackError;
    auto connection = _driven->signalTouchedObject.connect([&](const DocumentObject& object) {
        if (&object != _drivenObject) {
            return;
        }
        try {
            const auto session = _source->collaborationService().beginEditSession("deferred-touch");
            static_cast<void>(session);
        }
        catch (const std::exception& exception) {
            callbackError = exception.what();
        }
        catch (...) {
            callbackError = "beginEditSession failed";
        }
        {
            std::lock_guard lock(mutex);
            callbackFinished = true;
        }
        cv.notify_all();
    });
    std::thread commitThread;
    struct Cleanup
    {
        std::thread* worker {nullptr};
        fastsignals::connection* connection {nullptr};
        ~Cleanup()
        {
            if (connection) {
                connection->disconnect();
            }
            if (worker && worker->joinable()) {
                worker->join();
            }
        }
    } cleanup {&commitThread, &connection};

    commitThread = std::thread([&] {
        try {
            const auto result = _source->collaborationService().commitCompatibilityMutation({}, [&] {
                _sourceObject->Float.setValue(42.0);
            });
            if (!result.committed()) {
                commitError = result.message;
            }
        }
        catch (const std::exception& exception) {
            commitError = exception.what();
        }
        catch (...) {
            commitError = "commit failed";
        }
        {
            std::lock_guard lock(mutex);
            commitFinished = true;
        }
        cv.notify_all();
    });

    {
        std::unique_lock lock(mutex);
        ASSERT_TRUE(cv.wait_for(
            lock,
            std::chrono::seconds(5),
            [&] { return commitFinished && callbackFinished; }
        )) << "commitFinished="
           << commitFinished << " callbackFinished=" << callbackFinished;
    }
    if (commitThread.joinable()) {
        commitThread.join();
    }
    cleanup.worker = nullptr;
    connection.disconnect();
    cleanup.connection = nullptr;

    EXPECT_TRUE(commitError.empty()) << commitError;
    EXPECT_TRUE(callbackError.empty()) << callbackError;
    EXPECT_TRUE(_drivenObject->isTouched());
    EXPECT_FALSE(_source->getMutationReadiness().poisoned);
    EXPECT_FALSE(_driven->getMutationReadiness().poisoned);
}

TEST_F(DeferredExternalRecomputeTest, cancelledCloseClaimStillTouchesLiveTarget)
{
    std::mutex mutex;
    std::condition_variable cv;
    bool settled = false;
    bool releaseSettle = false;
    bool claimEntered = false;
    bool releaseClaim = false;
    bool dispatchQueued = false;
    std::thread closer;
    std::thread barrier;
    struct ReleaseLatches
    {
        std::mutex* mutex {nullptr};
        std::condition_variable* cv {nullptr};
        bool* releaseSettle {nullptr};
        bool* releaseClaim {nullptr};
        std::thread* closer {nullptr};
        std::thread* barrier {nullptr};
        ~ReleaseLatches()
        {
            if (mutex && cv && releaseSettle && releaseClaim) {
                std::lock_guard lock(*mutex);
                *releaseSettle = true;
                *releaseClaim = true;
            }
            if (cv) {
                cv->notify_all();
            }
            if (closer && closer->joinable()) {
                closer->join();
            }
            if (barrier && barrier->joinable()) {
                barrier->join();
            }
        }
    } releaseLatches {&mutex, &cv, &releaseSettle, &releaseClaim, &closer, &barrier};
    setProvisionalApplicationCloseClaimHookForTesting([&] {
        {
            std::lock_guard lock(mutex);
            claimEntered = true;
        }
        cv.notify_all();
        std::unique_lock lock(mutex);
        cv.wait_for(lock, std::chrono::seconds(5), [&] { return releaseClaim; });
    });
    setProvisionalCloseDispatchQueuedHookForTesting([&] {
        {
            std::lock_guard lock(mutex);
            dispatchQueued = true;
        }
        cv.notify_all();
    });

    std::atomic<int> touches {0};
    auto connection = _driven->signalTouchedObject.connect([&](const DocumentObject& object) {
        if (&object == _drivenObject) {
            ++touches;
        }
    });
    const auto modelKey = DocumentRevisionKey::objectModel(_drivenObject->getNameInDocument());
    const auto revisionBefore = _driven->collaborationRevisions().current(modelKey);
    _sourceObject->Float.setValue(42.0);

    barrier = std::thread([&] {
        App::Internal::DocumentStructuralCompatibilityTestAccess::runDeferredExternalRecomputeBarrier(
            *_source,
            *_sourceObject,
            [&] {
                {
                    std::lock_guard lock(mutex);
                    settled = true;
                }
                cv.notify_all();
                std::unique_lock lock(mutex);
                cv.wait_for(lock, std::chrono::seconds(5), [&] { return releaseSettle; });
            }
        );
    });
    {
        std::unique_lock lock(mutex);
        ASSERT_TRUE(cv.wait_for(lock, std::chrono::seconds(5), [&] { return settled; }));
    }

    bool closeSucceeded = true;
    closer = std::thread([&] {
        closeSucceeded = GetApplication().closeDocument(_drivenName.c_str());
    });
    {
        std::unique_lock lock(mutex);
        ASSERT_TRUE(cv.wait_for(lock, std::chrono::seconds(5), [&] { return claimEntered; }));
    }

    // Held across the rest of closeDocument(), so the claim is cancelled rather
    // than becoming an irrevocable close.
    auto admission = App::Internal::DocumentCommitCoordinatorTestAccess::holdPreparedMutationTarget(
        *_driven
    );
    {
        std::lock_guard lock(mutex);
        releaseSettle = true;
    }
    cv.notify_all();
    {
        std::unique_lock lock(mutex);
        ASSERT_TRUE(cv.wait_for(lock, std::chrono::seconds(5), [&] { return dispatchQueued; }));
    }
    {
        std::lock_guard lock(mutex);
        releaseClaim = true;
    }
    cv.notify_all();

    closer.join();
    barrier.join();
    releaseLatches.closer = nullptr;
    releaseLatches.barrier = nullptr;
    // The prepared admission is still held, so the owner task only queues a
    // repost. Release it, then drain the target lane for the single touch.
    setProvisionalApplicationCloseClaimHookForTesting(nullptr);
    setProvisionalCloseDispatchQueuedHookForTesting(nullptr);
    admission.reset();
    ASSERT_TRUE(_driven->collaborationService().runOnOwnerThread([] { return true; }));
    connection.disconnect();

    EXPECT_FALSE(closeSucceeded);
    EXPECT_NE(GetApplication().getDocument(_drivenName.c_str()), nullptr);
    EXPECT_EQ(touches.load(), 1);
    EXPECT_GT(_driven->collaborationRevisions().current(modelKey), revisionBefore);
    EXPECT_TRUE(_drivenObject->isTouched());
    EXPECT_FALSE(_source->getMutationReadiness().poisoned);
    EXPECT_FALSE(_driven->getMutationReadiness().poisoned);
}

TEST_F(DeferredExternalRecomputeTest, closeDuringExternalDependentCaptureSkipsBothTraversalModes)
{
    auto group = GetApplication().GetParameterGroupByPath("User parameter:BaseApp/Preferences/General");
    ASSERT_TRUE(group);
    const bool previous = group->GetBool("FineGrainedRecompute", true);
    struct RestorePreference
    {
        ParameterGrp::handle group;
        bool previous {false};
        ~RestorePreference()
        {
            if (group) {
                group->SetBool("FineGrainedRecompute", previous);
            }
        }
    } restore {group, previous};

    const auto exercise = [&](const bool fineGrained) {
        group->SetBool("FineGrainedRecompute", fineGrained);
        const std::string sourceName = GetApplication().getUniqueDocumentName("CaptureSource");
        const std::string drivenName = GetApplication().getUniqueDocumentName("CaptureDriven");
        auto* source = GetApplication().newDocument(sourceName.c_str(), "CaptureSource");
        auto* driven = GetApplication().newDocument(drivenName.c_str(), "CaptureDriven");
        ASSERT_NE(source, nullptr);
        ASSERT_NE(driven, nullptr);
        auto* sourceObject = source->addObject<FeatureTest>("SourceObj");
        auto* drivenObject = driven->addObject<FeatureTest>("DrivenObj");
        ASSERT_NE(sourceObject, nullptr);
        ASSERT_NE(drivenObject, nullptr);
        sourceObject->Float.setValue(6.0);
        drivenObject->Float.setValue(10.0);
        const auto directory = std::filesystem::temp_directory_path()
            / ("fc-capture-close-" + std::to_string(fineGrained));
        std::filesystem::create_directories(directory);
        ASSERT_TRUE(source->saveAs((directory / "source.FCStd").string().c_str()));
        ASSERT_TRUE(driven->saveAs((directory / "driven.FCStd").string().c_str()));
        const std::string expression = sourceName + "#" + sourceObject->getNameInDocument()
            + ".Float";
        drivenObject->setExpression(
            ObjectIdentifier(drivenObject->Float),
            std::shared_ptr<Expression>(Expression::parse(drivenObject, expression))
        );
        static_cast<void>(source->recompute());
        static_cast<void>(driven->recompute());
        sourceObject->Float.setValue(42.0);

        std::atomic<int> captures {0};
        App::Internal::DocumentStructuralCompatibilityTestAccess::setExternalDependentCaptureHook([&] {
            ++captures;
            static_cast<void>(GetApplication().closeDocument(drivenName.c_str()));
        });
        App::Internal::DocumentStructuralCompatibilityTestAccess::runDeferredExternalRecomputeBarrier(
            *source,
            *sourceObject,
            nullptr
        );
        App::Internal::DocumentStructuralCompatibilityTestAccess::setExternalDependentCaptureHook(
            nullptr
        );

        EXPECT_EQ(captures.load(), 1) << "fineGrained=" << fineGrained;
        EXPECT_EQ(GetApplication().getDocument(drivenName.c_str()), nullptr);
        EXPECT_FALSE(source->getMutationReadiness().poisoned);
        if (GetApplication().getDocument(sourceName.c_str())) {
            GetApplication().closeDocument(sourceName.c_str());
        }
        std::error_code error;
        std::filesystem::remove_all(directory, error);
    };

    exercise(true);
    exercise(false);
}

TEST_F(DeferredExternalRecomputeTest, preDeleteObserverClosesSibling)
{
    std::atomic<bool> siblingClosed {false};
    auto connection = GetApplication().signalDeleteDocument.connect([&](const Document& document) {
        if (std::string(document.getName()) != _sourceName) {
            return;
        }
        siblingClosed = GetApplication().closeDocument(_drivenName.c_str());
    });
    std::promise<bool> finished;
    auto result = finished.get_future();
    std::thread closer([&] {
        try {
            finished.set_value(GetApplication().closeDocument(_sourceName.c_str()));
        }
        catch (...) {
            finished.set_value(false);
        }
    });
    const auto status = result.wait_for(std::chrono::seconds(5));
    connection.disconnect();
    if (status != std::future_status::ready) {
        ADD_FAILURE() << "pre-delete observer close deadlocked on teardown admission";
        std::_Exit(2);
    }
    closer.join();
    EXPECT_TRUE(result.get());
    EXPECT_TRUE(siblingClosed.load());
    EXPECT_EQ(GetApplication().getDocument(_sourceName.c_str()), nullptr);
    EXPECT_EQ(GetApplication().getDocument(_drivenName.c_str()), nullptr);
}

TEST_F(DeferredExternalRecomputeTest, guiObserverCloseDuringStableSignalReturns)
{
    ScopedGuiTestDispatcher gui;
    std::atomic<bool> observerRan {false};
    std::atomic<bool> closeRejected {false};
    auto connection = _driven->signalBecameStable.connect([&](const Document&) {
        observerRan = true;
        closeRejected = !GetApplication().closeDocument(_drivenName.c_str());
    });
    std::atomic<bool> workerDone {false};
    std::thread worker([&] {
        try {
            App::Internal::DocumentStructuralCompatibilityTestAccess::emitStable(*_driven);
        }
        catch (...) {
        }
        workerDone = true;
    });
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!workerDone.load() && std::chrono::steady_clock::now() < deadline) {
        MainThreadSignalConfig::serviceMarshalledTasks(std::chrono::milliseconds(20));
    }
    if (!workerDone.load()) {
        ADD_FAILURE() << "stable-signal observer close did not return";
        std::_Exit(2);
    }
    worker.join();
    connection.disconnect();
    EXPECT_FALSE(gui.invokeTimedOut());
    EXPECT_TRUE(observerRan.load());
    EXPECT_TRUE(closeRejected.load());
    EXPECT_EQ(GetApplication().getDocument(_drivenName.c_str()), _driven);
    EXPECT_TRUE(GetApplication().closeDocument(_drivenName.c_str()));
}

TEST_F(DeferredExternalRecomputeTest, twoClosersWaitingOnGuardIgnoreSameNameReplacement)
{
    using Access = App::Internal::DocumentStructuralCompatibilityTestAccess;
    const auto originalId = _driven->collaborationIdentity().instanceId;
    std::mutex mutex;
    std::condition_variable cv;
    int entered = 0;
    bool releaseWait = false;
    int afterWait = 0;
    bool replacementReady = false;
    Document* replacement = nullptr;

    auto deleted = GetApplication().signalDeletedDocument.connect([&]() {
        if (GetApplication().getDocument(_drivenName.c_str())) {
            return;
        }
        replacement = GetApplication().newDocument(_drivenName.c_str(), "Replacement");
        {
            std::lock_guard lock(mutex);
            replacementReady = replacement != nullptr;
        }
        cv.notify_all();
    });

    struct ThreadJoin
    {
        std::thread* first {nullptr};
        std::thread* second {nullptr};
        ~ThreadJoin()
        {
            if (first && first->joinable()) {
                first->join();
            }
            if (second && second->joinable()) {
                second->join();
            }
        }
    };
    struct ReleaseWaiters
    {
        Document* document {nullptr};
        std::mutex* mutex {nullptr};
        std::condition_variable* cv {nullptr};
        bool* releaseWait {nullptr};
        bool dropped {false};
        ~ReleaseWaiters()
        {
            if (dropped || !document || !mutex || !cv || !releaseWait) {
                return;
            }
            if (GetApplication().getDocument(document->getName()) == document) {
                Access::dropStableNotification(*document);
            }
            {
                std::lock_guard lock(*mutex);
                *releaseWait = true;
            }
            cv->notify_all();
        }
    };
    std::thread first;
    std::thread second;
    ThreadJoin join {&first, &second};
    ReleaseWaiters release {_driven, &mutex, &cv, &releaseWait, false};

    Access::setStableCloseWaitHook([&] {
        std::unique_lock lock(mutex);
        ++entered;
        cv.notify_all();
        cv.wait_for(lock, std::chrono::seconds(5), [&] { return releaseWait; });
    });
    Access::setStableCloseAfterWaitHook([&] {
        int order = 0;
        {
            std::lock_guard lock(mutex);
            order = ++afterWait;
        }
        if (order == 1) {
            return;
        }
        std::unique_lock lock(mutex);
        cv.wait_for(lock, std::chrono::seconds(5), [&] { return replacementReady; });
    });
    Access::raiseStableNotification(*_driven);

    std::atomic<int> successes {0};
    std::atomic<int> failures {0};
    auto closeOnce = [&] {
        if (GetApplication().closeDocument(_drivenName.c_str())) {
            ++successes;
        }
        else {
            ++failures;
        }
    };
    first = std::thread(closeOnce);
    second = std::thread(closeOnce);
    {
        std::unique_lock lock(mutex);
        ASSERT_TRUE(cv.wait_for(lock, std::chrono::seconds(5), [&] { return entered == 2; }));
        Access::dropStableNotification(*_driven);
        release.dropped = true;
        releaseWait = true;
    }
    cv.notify_all();
    first.join();
    second.join();
    join.first = nullptr;
    join.second = nullptr;
    Access::setStableCloseWaitHook(nullptr);
    Access::setStableCloseAfterWaitHook(nullptr);
    deleted.disconnect();

    EXPECT_EQ(successes.load(), 1);
    EXPECT_EQ(failures.load(), 1);
    ASSERT_NE(replacement, nullptr);
    EXPECT_EQ(GetApplication().getDocument(_drivenName.c_str()), replacement);
    EXPECT_NE(replacement->collaborationIdentity().instanceId, originalId);
}

TEST_F(DeferredExternalRecomputeTest, provisionalGuiSealReplaysTouchWhenCloseRefused)
{
    using Access = App::Internal::DocumentStructuralCompatibilityTestAccess;
    ScopedGuiTestDispatcher gui;
    const auto modelKey = DocumentRevisionKey::objectModel(_drivenObject->getNameInDocument());
    const auto revisionBefore = _driven->collaborationRevisions().current(modelKey);
    std::atomic<int> touches {0};
    auto connection = _driven->signalTouchedObject.connect([&](const DocumentObject& object) {
        if (&object == _drivenObject) {
            ++touches;
        }
    });

    std::mutex mutex;
    std::condition_variable cv;
    bool lockHeld = false;
    bool closeFinished = false;
    std::thread locker([&] {
        std::unique_lock commit(Access::commitMutex(*_driven));
        {
            std::lock_guard lock(mutex);
            lockHeld = true;
        }
        cv.notify_all();
        std::unique_lock lock(mutex);
        cv.wait_for(lock, std::chrono::seconds(5), [&] { return closeFinished; });
    });
    struct JoinLocker
    {
        std::thread* thread {nullptr};
        std::mutex* mutex {nullptr};
        std::condition_variable* cv {nullptr};
        bool* closeFinished {nullptr};
        ~JoinLocker()
        {
            if (!thread) {
                return;
            }
            if (mutex && cv && closeFinished) {
                std::lock_guard lock(*mutex);
                *closeFinished = true;
            }
            if (cv) {
                cv->notify_all();
            }
            if (thread->joinable()) {
                thread->join();
            }
        }
    } joinLocker {&locker, &mutex, &cv, &closeFinished};
    {
        std::unique_lock lock(mutex);
        ASSERT_TRUE(cv.wait_for(lock, std::chrono::seconds(5), [&] { return lockHeld; }));
    }

    std::string barrierError;
    _sourceObject->Float.setValue(42.0);
    Access::setProvisionalCloseSealHook([&] {
        try {
            Access::runDeferredExternalRecomputeBarrier(*_source, *_sourceObject, [&] {
                Access::setStableNotificationDeferred(*_source, true);
            });
        }
        catch (const std::exception& exception) {
            barrierError = exception.what();
        }
    });
    const bool closed = GetApplication().closeDocument(_drivenName.c_str());
    Access::setProvisionalCloseSealHook(nullptr);
    Access::setStableNotificationDeferred(*_source, false);
    {
        std::lock_guard lock(mutex);
        closeFinished = true;
    }
    cv.notify_all();
    locker.join();

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (touches.load() == 0 && std::chrono::steady_clock::now() < deadline) {
        MainThreadSignalConfig::serviceMarshalledTasks(std::chrono::milliseconds(20));
    }
    connection.disconnect();
    EXPECT_FALSE(gui.invokeTimedOut());
    EXPECT_FALSE(closed);
    EXPECT_TRUE(barrierError.empty()) << barrierError;
    EXPECT_EQ(touches.load(), 1);
    EXPECT_EQ(_driven->collaborationRevisions().current(modelKey), revisionBefore + 1);
    EXPECT_EQ(GetApplication().getDocument(_drivenName.c_str()), _driven);
    EXPECT_FALSE(_source->getMutationReadiness().poisoned);
    EXPECT_FALSE(_driven->getMutationReadiness().poisoned);
}

TEST_F(DeferredExternalRecomputeTest, activeCloseCommandReplaysTouchWhenDispatchRejected)
{
    using Access = App::Internal::DocumentStructuralCompatibilityTestAccess;
    const auto modelKey = DocumentRevisionKey::objectModel(_drivenObject->getNameInDocument());
    const auto revisionBefore = _driven->collaborationRevisions().current(modelKey);
    std::mutex mutex;
    std::condition_variable cv;
    bool closeWaiting = false;
    bool releaseAdmission = false;
    bool admissionHeld = false;
    int touches = 0;

    auto connection = _driven->signalTouchedObject.connect([&](const DocumentObject& object) {
        if (&object != _drivenObject) {
            return;
        }
        std::lock_guard lock(mutex);
        ++touches;
        cv.notify_all();
    });

    std::thread admissionThread;
    struct JoinAdmission
    {
        std::thread* thread {nullptr};
        std::mutex* mutex {nullptr};
        std::condition_variable* cv {nullptr};
        bool* release {nullptr};
        ~JoinAdmission()
        {
            if (!thread) {
                return;
            }
            if (mutex && cv && release) {
                std::lock_guard lock(*mutex);
                *release = true;
            }
            if (cv) {
                cv->notify_all();
            }
            if (thread->joinable()) {
                thread->join();
            }
        }
    } joinAdmission {&admissionThread, &mutex, &cv, &releaseAdmission};

    struct ReleaseDepth
    {
        Document* document {nullptr};
        bool dropped {false};
        ~ReleaseDepth()
        {
            if (dropped || !document) {
                return;
            }
            if (GetApplication().getDocument(document->getName()) == document) {
                Access::dropStableNotification(*document);
            }
        }
    } depth {_driven, false};

    Access::setStableCloseWaitHook([&] {
        std::lock_guard lock(mutex);
        closeWaiting = true;
        cv.notify_all();
    });
    _sourceObject->Float.setValue(42.0);
    Access::raiseStableNotification(*_driven);

    auto handle = _driven->executionHandle();
    DocumentCommand command;
    command.kind = DocumentCommandKind::Close;
    command.document = handle.identity();
    const auto outcome = handle.trySubmit(std::move(command));
    ASSERT_EQ(outcome.result, DocumentCommandSubmitResult::Accepted);
    DocumentCommandHandle commandHandle(outcome.commandId, handle.identity());
    {
        std::unique_lock lock(mutex);
        ASSERT_TRUE(cv.wait_for(lock, std::chrono::seconds(5), [&] { return closeWaiting; }));
    }

    try {
        Access::runDeferredExternalRecomputeBarrier(*_source, *_sourceObject, nullptr);
    }
    catch (const Base::Exception& exception) {
        FAIL() << exception.what();
    }
    admissionThread = std::thread([&] {
        auto admission = App::Internal::DocumentCommitCoordinatorTestAccess::holdPreparedMutationTarget(
            *_driven);
        {
            std::lock_guard lock(mutex);
            admissionHeld = true;
        }
        cv.notify_all();
        std::unique_lock lock(mutex);
        cv.wait_for(lock, std::chrono::seconds(5), [&] { return releaseAdmission; });
        static_cast<void>(admission);
    });
    {
        std::unique_lock lock(mutex);
        ASSERT_TRUE(cv.wait_for(lock, std::chrono::seconds(5), [&] { return admissionHeld; }));
    }
    Access::dropStableNotification(*_driven);
    depth.dropped = true;

    const auto commandDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!commandHandle.status().terminal()
           && std::chrono::steady_clock::now() < commandDeadline) {
        std::this_thread::yield();
    }
    ASSERT_TRUE(commandHandle.status().terminal());
    EXPECT_EQ(commandHandle.status().state, DocumentCommandState::Failed);
    EXPECT_EQ(GetApplication().getDocument(_drivenName.c_str()), _driven);

    {
        std::lock_guard lock(mutex);
        releaseAdmission = true;
    }
    cv.notify_all();
    admissionThread.join();
    {
        std::unique_lock lock(mutex);
        ASSERT_TRUE(cv.wait_for(lock, std::chrono::seconds(5), [&] { return touches == 1; }));
    }
    connection.disconnect();
    Access::setStableCloseWaitHook(nullptr);
    EXPECT_EQ(_driven->collaborationRevisions().current(modelKey), revisionBefore + 1);
    EXPECT_FALSE(_source->getMutationReadiness().poisoned);
    EXPECT_FALSE(_driven->getMutationReadiness().poisoned);
}

TEST_F(DeferredExternalRecomputeTest, irrevocableCloseAdvancesObserverChainOnce)
{
    using Access = App::Internal::DocumentStructuralCompatibilityTestAccess;
    const std::string siblingName = GetApplication().getUniqueDocumentName("ExtRecomputeSibling");
    auto* sibling = GetApplication().newDocument(siblingName.c_str(), "Sibling");
    ASSERT_NE(sibling, nullptr);
    auto* siblingObject = sibling->addObject<FeatureTest>("SiblingObj");
    ASSERT_NE(siblingObject, nullptr);
    siblingObject->Float.setValue(12.0);
    ASSERT_TRUE(sibling->saveAs((_directory / "sibling.FCStd").string().c_str()));
    const std::string expression = _sourceName + "#" + _sourceObject->getNameInDocument() + ".Float";
    siblingObject->setExpression(
        ObjectIdentifier(siblingObject->Float),
        std::shared_ptr<Expression>(Expression::parse(siblingObject, expression)));
    static_cast<void>(_source->recompute());
    static_cast<void>(sibling->recompute());

    std::atomic<int> siblingTouches {0};
    auto connection = sibling->signalTouchedObject.connect([&](const DocumentObject& object) {
        if (&object == siblingObject) {
            ++siblingTouches;
        }
    });
    std::weak_ptr<void> chain;
    std::atomic<bool> drivenClosed {false};
    Access::setDeferredObserverChainHook([&](std::weak_ptr<void> observed) { chain = std::move(observed); });
    Access::setDeferredObserverEnqueueHook([&] {
        drivenClosed = GetApplication().closeDocument(_drivenName.c_str());
    });
    _sourceObject->Float.setValue(42.0);
    Access::runDeferredExternalRecomputeBarrier(*_source, *_sourceObject, nullptr);
    Access::setDeferredObserverEnqueueHook(nullptr);
    Access::setDeferredObserverChainHook(nullptr);
    ASSERT_TRUE(sibling->collaborationService().runOnOwnerThread([] { return true; }));
    connection.disconnect();

    EXPECT_TRUE(drivenClosed.load());
    EXPECT_EQ(GetApplication().getDocument(_drivenName.c_str()), nullptr);
    EXPECT_EQ(siblingTouches.load(), 1);
    EXPECT_TRUE(chain.expired());
    EXPECT_FALSE(sibling->getMutationReadiness().poisoned);
    EXPECT_FALSE(_source->getMutationReadiness().poisoned);
    GetApplication().closeDocument(siblingName.c_str());
}

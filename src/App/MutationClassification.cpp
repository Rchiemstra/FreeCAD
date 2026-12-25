// SPDX-License-Identifier: LGPL-2.1-or-later

#include "MutationClassification.h"
#include "ScopedDocumentMutation.h"
#include "RecoveryAdmission.h"
#include "private/PreparedLabelReferenceUpdates.h"

#include "Document.h"
#include "DocumentExecutionLane.h"
#include "DocumentObject.h"
#include "DocumentWouldBlock.h"
#include "PropertyContainer.h"

#include <Base/Exception.h>
#include <Base/PyObjectBase.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <functional>
#include <exception>
#include <limits>
#include <mutex>
#include <thread>

#if defined(FREECAD_DOCUMENTFILEWRITER_TEST_API)
namespace App::Internal
{
std::atomic<void (*)()> admissionBlockedHook {nullptr};
void setAdmissionBlockedHookForTesting(void (*hook)()) noexcept
{
    admissionBlockedHook.store(hook, std::memory_order_release);
}
}
#endif

namespace App::Internal
{
class PropertyWriterSpan final
{
public:
    explicit PropertyWriterSpan(Document* document)
        : _span(document)
    {}

private:
    Document::WriterSpanScope _span;
};
}  // namespace App::Internal

namespace
{
void notifyAdmissionBlockedForTesting() noexcept
{
#if defined(FREECAD_DOCUMENTFILEWRITER_TEST_API)
    if (auto hook = App::Internal::admissionBlockedHook.load(std::memory_order_acquire)) {
        hook();
    }
#endif
}

struct AtomicPresentationMutationAdmission
{
    std::mutex mutex;
    std::condition_variable refreshChanged;
    const App::Document* target {nullptr};
    const App::DocumentRevisionIndex* targetRevisionIndex {nullptr};
    std::thread::id owner;
    unsigned int legacyDepth {0};
    unsigned int preparedDepth {0};
    unsigned int legacyReadOnlyDepth {0};
    unsigned int preparedReadOnlyDepth {0};
    std::thread::id refreshOwner;
    unsigned int refreshDepth {0};
    std::deque<App::RecoveryAdmission*> recoveryQueue;
    std::thread::id externalTouchOwner {};
    unsigned int externalTouchDepth {0};
    std::vector<std::function<void()>> deferredExternalTouches;
    struct PropertySetterCount
    {
        std::thread::id threadId;
        unsigned int ambientDepth {0};
        unsigned int targetDepth {0};
    };
    std::vector<PropertySetterCount> activePropertySetters;
    struct SetterOwnerDispatch
    {
        std::thread::id threadId;
        const App::Document* document {nullptr};
    };
    std::vector<SetterOwnerDispatch> setterOwnerDispatches;
};

thread_local const App::DocumentRevisionIndex* coordinatorRevisionGrantIndex {nullptr};
thread_local unsigned int coordinatorRevisionGrantDepth {0};
thread_local unsigned int callingThreadRefreshDepth {0};

AtomicPresentationMutationAdmission& atomicPresentationMutationAdmission()
{
    // A prepared commit may execute arbitrary extension code. Keep its
    // admission state alive through late extension teardown, and make it
    // process-scoped so joined worker threads cannot escape an owner-thread
    // mutation/read-only boundary merely because thread_local state is empty.
    static auto* admission = new AtomicPresentationMutationAdmission;
    return *admission;
}

unsigned int mutationTargetDepth(
    const AtomicPresentationMutationAdmission& admission) noexcept
{
    return admission.legacyDepth + admission.preparedDepth;
}

unsigned int readOnlyTargetDepth(
    const AtomicPresentationMutationAdmission& admission) noexcept
{
    return admission.legacyReadOnlyDepth + admission.preparedReadOnlyDepth;
}

bool hasCallerAmbientSetter(const AtomicPresentationMutationAdmission& admission,
                            std::thread::id caller) noexcept
{
    return std::any_of(admission.activePropertySetters.begin(),
                       admission.activePropertySetters.end(),
                       [caller](const auto& entry) {
                           return entry.threadId == caller && entry.ambientDepth != 0;
                       });
}

bool isSetterWaitingForOwnerDispatch(const AtomicPresentationMutationAdmission& admission,
                                     const App::Document* document,
                                     std::thread::id threadId) noexcept
{
    return std::any_of(admission.setterOwnerDispatches.begin(),
                       admission.setterOwnerDispatches.end(),
                       [document, threadId](const auto& entry) {
                           return entry.threadId == threadId && entry.document == document;
                       });
}

bool hasForeignAmbientSetter(const AtomicPresentationMutationAdmission& admission,
                             const App::Document& document,
                             std::thread::id caller) noexcept
{
    const bool ownerServicingSetter = document.isCollaborationOwnerThread();
    return std::any_of(admission.activePropertySetters.begin(),
                       admission.activePropertySetters.end(),
                       [&](const auto& entry) {
                           return entry.threadId != caller && entry.ambientDepth != 0
                               && !(ownerServicingSetter
                                    && isSetterWaitingForOwnerDispatch(
                                        admission, &document, entry.threadId));
                       });
}

bool hasBlockingPropertySetter(const AtomicPresentationMutationAdmission& admission,
                               const App::Document& document,
                               std::thread::id caller) noexcept
{
    const bool ownerServicingSetter = document.isCollaborationOwnerThread();
    return std::any_of(admission.activePropertySetters.begin(),
                       admission.activePropertySetters.end(),
                       [&](const auto& entry) {
                           return entry.threadId == caller
                               || !(ownerServicingSetter && entry.ambientDepth != 0
                                    && isSetterWaitingForOwnerDispatch(
                                        admission, &document, entry.threadId));
                       });
}

void enforceAtomicPresentationMutationTargetLocked(
    AtomicPresentationMutationAdmission& admission,
    const App::Document& document)
{
    if (!admission.target) {
        return;
    }
    if (readOnlyTargetDepth(admission) != 0) {
        const_cast<App::Document*>(admission.target)
            ->noteCollaborationReadOnlyMutationAttempt();
        throw Base::RuntimeError(
            "mutation is unavailable during a collaboration postcondition check");
    }
    if (admission.owner != std::this_thread::get_id()) {
        // Off-owner callers that hold admission may hop document work onto the
        // lane owner via dispatchToOwner; allow that owner to mutate the same
        // target document while the admitting thread waits for the hop.
        const App::DocumentExecutionLane* lane = document.executionLane();
        if (!(lane && lane->isOwnerThread() && admission.target == &document)) {
            throw Base::RuntimeError(
                "mutation is unavailable from a non-owner thread during an atomic presentation callback");
        }
    }
    if (admission.target != &document) {
        throw Base::RuntimeError(
            "cross-document mutation of document '" + std::string(document.getName())
            + "' is unavailable while the atomic presentation callback targets document '"
            + std::string(admission.target->getName()) + "'");
    }
}

bool acquirePropertySetterAdmission(const App::Document& document)
{
    App::ScopedDocumentMutation::check(document);
    auto& admission = atomicPresentationMutationAdmission();
    std::lock_guard lock(admission.mutex);
    enforceAtomicPresentationMutationTargetLocked(admission, document);
    const auto caller = std::this_thread::get_id();
    const bool ambient = (admission.target == nullptr);
    auto it = std::find_if(admission.activePropertySetters.begin(),
                           admission.activePropertySetters.end(),
                           [caller](const auto& entry) { return entry.threadId == caller; });
    if (it == admission.activePropertySetters.end()) {
        admission.activePropertySetters.push_back(
            {caller, ambient ? 1U : 0U, ambient ? 0U : 1U});
    }
    else {
        auto& depth = ambient ? it->ambientDepth : it->targetDepth;
        ++depth;
    }
    return ambient;
}

void releasePropertySetterAdmission(bool ambient) noexcept
{
    bool notifyWaiters = false;
    {
        auto& admission = atomicPresentationMutationAdmission();
        std::lock_guard lock(admission.mutex);
        const auto caller = std::this_thread::get_id();
        auto it = std::find_if(
            admission.activePropertySetters.begin(),
            admission.activePropertySetters.end(),
            [caller](const auto& entry) { return entry.threadId == caller; });
        if (it != admission.activePropertySetters.end()) {
            auto& depth = ambient ? it->ambientDepth : it->targetDepth;
            --depth;
            notifyWaiters = ambient && depth == 0;
            if (it->ambientDepth == 0 && it->targetDepth == 0) {
                admission.activePropertySetters.erase(it);
            }
        }
    }
    if (notifyWaiters) {
        atomicPresentationMutationAdmission().refreshChanged.notify_all();
    }
}

struct PendingPropertySpan
{
    const App::Property* property {nullptr};
    std::optional<bool> ambient;
    std::size_t sequence {0};
    std::unique_ptr<App::Internal::PropertyWriterSpan> writer;
};

struct PropertyMutationAdmissionThreadState
{
    std::vector<PendingPropertySpan> pending;
    std::vector<const App::Property*> owners;
    std::size_t nextSequence {0};

    ~PropertyMutationAdmissionThreadState() noexcept
    {
        while (!pending.empty()) {
            const auto ambient = pending.back().ambient;
            pending.pop_back();
            if (ambient) {
                releasePropertySetterAdmission(*ambient);
            }
        }
    }
};

PropertyMutationAdmissionThreadState& propertyMutationAdmissionThreadState()
{
    thread_local PropertyMutationAdmissionThreadState state;
    return state;
}

std::vector<std::function<void()>> takeReadyExternalTouches(
    AtomicPresentationMutationAdmission& admission)
{
    if (admission.target || admission.refreshDepth != 0 || admission.externalTouchDepth != 0
        || !admission.recoveryQueue.empty()) {
        return {};
    }
    std::vector<std::function<void()>> taken;
    taken.swap(admission.deferredExternalTouches);
    return taken;
}

void runDeferredExternalTouches(std::vector<std::function<void()>> callbacks) noexcept
{
    for (auto& callback : callbacks) {
        try {
            if (callback) {
                callback();
            }
        }
        catch (...) {
        }
    }
}

bool revisionMutationAllowedLocked(
    AtomicPresentationMutationAdmission& admission,
    const App::DocumentRevisionIndex& index) noexcept
{
    if (!admission.target) {
        return true;
    }
    if (readOnlyTargetDepth(admission) != 0) {
        const_cast<App::Document*>(admission.target)
            ->noteCollaborationReadOnlyMutationAttempt();
        return false;
    }
    return admission.owner == std::this_thread::get_id()
        && admission.targetRevisionIndex == &index
        && coordinatorRevisionGrantIndex == &index
        && coordinatorRevisionGrantDepth != 0;
}

void beginMutationTarget(App::Document& document, bool prepared, bool readOnly)
{
    std::optional<Base::PyGILStateRelease> release;
    auto& admission = atomicPresentationMutationAdmission();
    std::unique_lock lock(admission.mutex);
    const auto caller = std::this_thread::get_id();
    const auto foreignSetterBlocks = [&] {
        return !admission.target && hasForeignAmbientSetter(admission, document, caller);
    };
    const auto foreignExternalTouchBlocks = [&] {
        return admission.externalTouchDepth != 0 && admission.externalTouchOwner != caller;
    };
    while (foreignExternalTouchBlocks() || foreignSetterBlocks()) {
        if (foreignSetterBlocks() && App::DocumentWouldBlock::isGuiThread()) {
            throw Base::RuntimeError(
                "a property setter is active on another thread and cannot be drained on the GUI thread");
        }
        if (!release && Py_IsInitialized() && PyGILState_Check()) {
            lock.unlock();
            release.emplace();
            lock.lock();
            continue;
        }
        notifyAdmissionBlockedForTesting();
        admission.refreshChanged.wait(lock);
    }
    // A refresh may call back into admission on its own thread. Refuse that
    // too: otherwise its remaining provider work would run under the new
    // target, or a worker could hold locks while waiting for the GUI callback.
    if (admission.refreshDepth != 0
        || (!admission.target && !admission.recoveryQueue.empty())) {
        throw App::LivePresentationRefreshInProgress(
            admission.refreshOwner != caller && !App::DocumentWouldBlock::isGuiThread());
    }
    if ((!admission.target && hasCallerAmbientSetter(admission, caller))
        || (readOnly && hasBlockingPropertySetter(admission, document, caller))) {
        throw Base::RuntimeError(
            "an atomic presentation mutation target cannot begin while a property setter is active");
    }
    if (admission.target
        && (admission.target != &document || admission.owner != caller)) {
        throw Base::RuntimeError(
            "an atomic presentation mutation target is already active in this process");
    }
    // Public compatibility nesting must never acquire or release a slice of a
    // coordinator-owned boundary. Conversely, a prepared mutation cannot be
    // embedded in a caller-owned legacy scope whose lifetime it cannot prove.
    if ((prepared && admission.legacyDepth != 0)
        || (!prepared && admission.preparedDepth != 0)) {
        throw Base::RuntimeError(
            "atomic presentation mutation target ownership cannot be mixed");
    }
    auto& depth = prepared ? admission.preparedDepth : admission.legacyDepth;
    auto& readOnlyDepth = prepared ? admission.preparedReadOnlyDepth
                                   : admission.legacyReadOnlyDepth;
    if (depth == std::numeric_limits<unsigned int>::max()
        || (readOnly
            && readOnlyDepth == std::numeric_limits<unsigned int>::max())) {
        throw Base::RuntimeError("atomic presentation mutation target depth overflow");
    }
    if (!admission.target) {
        admission.target = &document;
        admission.targetRevisionIndex = &document.collaborationRevisions();
        admission.owner = caller;
    }
    ++depth;
    if (readOnly) {
        ++readOnlyDepth;
    }
}

void endMutationTarget(const App::Document& document,
                       bool prepared,
                       bool readOnly) noexcept
{
    try {
        const App::Document* releasedDocument = nullptr;
        std::vector<std::function<void()>> deferred;
        {
            auto& admission = atomicPresentationMutationAdmission();
            std::lock_guard lock(admission.mutex);
            auto& depth = prepared ? admission.preparedDepth : admission.legacyDepth;
            auto& readOnlyDepth = prepared ? admission.preparedReadOnlyDepth
                                           : admission.legacyReadOnlyDepth;
            if (admission.target != &document
                || admission.owner != std::this_thread::get_id() || depth == 0
                || (readOnly && readOnlyDepth == 0)) {
                return;
            }
            if (readOnly) {
                --readOnlyDepth;
            }
            --depth;
            if (mutationTargetDepth(admission) == 0) {
                releasedDocument = admission.target;
                admission.target = nullptr;
                admission.targetRevisionIndex = nullptr;
                admission.owner = std::thread::id {};
                admission.legacyReadOnlyDepth = 0;
                admission.preparedReadOnlyDepth = 0;
            }
            deferred = takeReadyExternalTouches(admission);
        }
        if (releasedDocument) {
            atomicPresentationMutationAdmission().refreshChanged.notify_all();
            notifyDocumentExecutionLaneCloseAdmissionReleased(*releasedDocument);
            App::notifyDocumentExecutionLaneCloseWaiters();
        }
        runDeferredExternalTouches(std::move(deferred));
    }
    catch (...) {
        // Teardown is noexcept. A mutex failure must not replace the original
        // operation result or exception.
    }
}

using App::CollaborationContainerKind;
using App::CollaborationMutationSource;
using App::CollaborationPropertyFamily;
using App::DocumentRevisionKey;
using App::DocumentRevisionPublicationRequest;
using App::MutationClassificationInput;
using App::MutationKind;
using App::MutationRevisionEffects;

MutationRevisionEffects unknownMutation()
{
    return {{DocumentRevisionKey::unknownModelMutation(), std::nullopt}};
}

MutationRevisionEffects canonicalEffects(MutationRevisionEffects effects)
{
    const auto less = [](const DocumentRevisionPublicationRequest& left,
                         const DocumentRevisionPublicationRequest& right) {
        if (left.key != right.key) {
            return left.key < right.key;
        }
        return left.stableObjectIdentity < right.stableObjectIdentity;
    };
    const auto equal = [](const DocumentRevisionPublicationRequest& left,
                          const DocumentRevisionPublicationRequest& right) {
        return left.key == right.key
            && left.stableObjectIdentity == right.stableObjectIdentity;
    };
    std::sort(effects.begin(), effects.end(), less);
    effects.erase(std::unique(effects.begin(), effects.end(), equal), effects.end());
    return effects;
}

bool hasValidObjectIdentity(const MutationClassificationInput& input)
{
    return !input.objectName.empty() && input.stableObjectIdentity
        && !input.stableObjectIdentity->empty();
}

bool isStrictObjectSite(const MutationClassificationInput& input)
{
    return input.containerKind == CollaborationContainerKind::DocumentObject
        && hasValidObjectIdentity(input);
}

bool isStrictDocumentSite(const MutationClassificationInput& input)
{
    return input.containerKind == CollaborationContainerKind::Document && input.objectName.empty()
        && !input.stableObjectIdentity;
}

DocumentRevisionPublicationRequest objectEffect(const DocumentRevisionKey& key,
                                                const MutationClassificationInput& input)
{
    return {key, input.stableObjectIdentity};
}

}  // namespace

App::Document* App::documentFromPropertyContainer(const PropertyContainer* container)
{
    if (!container) {
        return nullptr;
    }
    if (const auto* document = dynamic_cast<const Document*>(container)) {
        return const_cast<Document*>(document);
    }
    if (const auto* object = dynamic_cast<const DocumentObject*>(container)) {
        return object->getDocument();
    }
    return nullptr;
}


App::CollaborationExternalTouchLease::CollaborationExternalTouchLease(std::function<void()> retry)
{
    auto& admission = atomicPresentationMutationAdmission();
    std::lock_guard lock(admission.mutex);
    const auto caller = std::this_thread::get_id();
    if (admission.target || admission.refreshDepth != 0 || !admission.recoveryQueue.empty()
        || (admission.externalTouchDepth != 0 && admission.externalTouchOwner != caller)
        || admission.externalTouchDepth == std::numeric_limits<unsigned int>::max()) {
        if (retry) {
            admission.deferredExternalTouches.push_back(std::move(retry));
        }
        return;
    }
    if (admission.externalTouchDepth == 0) {
        admission.externalTouchOwner = caller;
    }
    ++admission.externalTouchDepth;
    _acquired = true;
}

App::CollaborationExternalTouchLease::~CollaborationExternalTouchLease() noexcept
{
    if (!_acquired) {
        return;
    }
    std::vector<std::function<void()>> deferred;
    {
        auto& admission = atomicPresentationMutationAdmission();
        std::lock_guard lock(admission.mutex);
        if (admission.externalTouchDepth != 0) {
            --admission.externalTouchDepth;
        }
        if (admission.externalTouchDepth == 0) {
            admission.externalTouchOwner = std::thread::id {};
        }
        admission.refreshChanged.notify_all();
        deferred = takeReadyExternalTouches(admission);
    }
    runDeferredExternalTouches(std::move(deferred));
}

App::RecoveryAdmission::RecoveryAdmission()
{
    auto& admission = atomicPresentationMutationAdmission();
    std::lock_guard lock(admission.mutex);
    admission.recoveryQueue.push_back(this);
}

bool App::RecoveryAdmission::tryAcquire()
{
    auto& admission = atomicPresentationMutationAdmission();
    std::lock_guard lock(admission.mutex);
    if (acquired) {
        return true;
    }
    if (admission.target || admission.refreshDepth != 0 || admission.externalTouchDepth != 0
        || admission.recoveryQueue.empty() || admission.recoveryQueue.front() != this) {
        return false;
    }
    admission.recoveryQueue.pop_front();
    admission.refreshOwner = std::this_thread::get_id();
    admission.refreshDepth = 1;
    callingThreadRefreshDepth = 1;
    acquired = true;
    return true;
}

void App::RecoveryAdmission::acquire()
{
    // Only recovery workers wait; never block the GUI or hold the Python GIL.
    if (DocumentWouldBlock::isGuiThread()) {
        throw Base::RuntimeError("recovery admission cannot wait on the GUI thread");
    }
    std::optional<Base::PyGILStateRelease> release;
    if (Py_IsInitialized() && PyGILState_Check()) {
        release.emplace();
    }
    auto& admission = atomicPresentationMutationAdmission();
    std::unique_lock lock(admission.mutex);
    admission.refreshChanged.wait(lock, [&] {
        if (acquired) {
            return true;
        }
        if (admission.target || admission.refreshDepth != 0 || admission.externalTouchDepth != 0
            || admission.recoveryQueue.empty() || admission.recoveryQueue.front() != this) {
            notifyAdmissionBlockedForTesting();
            return false;
        }
        admission.recoveryQueue.pop_front();
        admission.refreshOwner = std::this_thread::get_id();
        admission.refreshDepth = 1;
        callingThreadRefreshDepth = 1;
        acquired = true;
        return true;
    });
}

App::RecoveryAdmission::~RecoveryAdmission() noexcept
{
    std::vector<std::function<void()>> deferred;
    {
        auto& admission = atomicPresentationMutationAdmission();
        std::lock_guard lock(admission.mutex);
        if (acquired) {
            // The final release belongs to the thread that acquired the reservation.
            if (admission.refreshOwner != std::this_thread::get_id()
                || admission.refreshDepth != 1) {
                std::terminate();
            }
            callingThreadRefreshDepth = 0;
            admission.refreshDepth = 0;
            admission.refreshOwner = {};
        }
        else {
            const auto it = std::find(admission.recoveryQueue.begin(),
                                      admission.recoveryQueue.end(), this);
            if (it != admission.recoveryQueue.end()) {
                admission.recoveryQueue.erase(it);
            }
        }
        admission.refreshChanged.notify_all();
        deferred = takeReadyExternalTouches(admission);
    }
    runDeferredExternalTouches(std::move(deferred));
}

App::LivePresentationRefreshScope::LivePresentationRefreshScope() noexcept
{
    if (callingThreadRefreshDepth != 0) {
        // This thread already holds the process refresh reservation; nested
        // guards must not fail try_to_lock under admission.mutex contention.
        ++callingThreadRefreshDepth;
        _acquired = true;
        return;
    }
    try {
        auto& admission = atomicPresentationMutationAdmission();
        std::unique_lock lock(admission.mutex, std::try_to_lock);
        const auto caller = std::this_thread::get_id();
        if (!lock.owns_lock() || admission.target || admission.externalTouchDepth != 0
            || (!admission.recoveryQueue.empty() && admission.refreshDepth == 0)
            || (admission.refreshDepth != 0 && admission.refreshOwner != caller)
            || admission.refreshDepth == std::numeric_limits<unsigned int>::max()) {
            return;
        }
        admission.refreshOwner = caller;
        ++admission.refreshDepth;
        callingThreadRefreshDepth = 1;
        _acquired = true;
    }
    catch (...) {
        // Refresh is optional. Fail closed so the caller can defer it.
    }
}

App::LivePresentationRefreshScope::~LivePresentationRefreshScope() noexcept
{
    if (!_acquired) {
        return;
    }
    if (callingThreadRefreshDepth > 1) {
        --callingThreadRefreshDepth;
        return;
    }
    try {
        std::vector<std::function<void()>> deferred;
        {
            auto& admission = atomicPresentationMutationAdmission();
            std::lock_guard lock(admission.mutex);
            if (admission.refreshOwner != std::this_thread::get_id()
                || admission.refreshDepth == 0) {
                return;
            }
            callingThreadRefreshDepth = 0;
            if (--admission.refreshDepth == 0) {
                admission.refreshOwner = std::thread::id {};
                admission.refreshChanged.notify_all();
            }
            deferred = takeReadyExternalTouches(admission);
        }
        runDeferredExternalTouches(std::move(deferred));
    }
    catch (...) {
        // Teardown is noexcept and must not replace a provider exception.
    }
}

bool App::Internal::PreparedLabelReferenceUpdates::presentationRefreshOnCallingThread() noexcept
{
    try {
        auto& admission = atomicPresentationMutationAdmission();
        std::lock_guard lock(admission.mutex);
        return admission.refreshDepth != 0
            && admission.refreshOwner == std::this_thread::get_id();
    }
    catch (...) {
        // Without proof of presentation replay, retain normal edit semantics.
        return false;
    }
}

App::LivePresentationRefreshInProgress::LivePresentationRefreshInProgress(bool deferrable)
    : Base::RuntimeError("an idle live presentation refresh is active in this process")
    , _deferrable(deferrable)
{}

bool App::waitForLivePresentationRefresh()
{
    if (DocumentWouldBlock::isGuiThread()) {
        return false;
    }
    // Declaration order also releases the admission mutex before reacquiring
    // the GIL: Python-backed GUI refresh may itself need that mutex.
    std::optional<Base::PyGILStateRelease> release;
    if (Py_IsInitialized() && PyGILState_Check()) {
        release.emplace();
    }
    auto& admission = atomicPresentationMutationAdmission();
    std::unique_lock lock(admission.mutex);
    if (admission.refreshDepth != 0
        && admission.refreshOwner == std::this_thread::get_id()) {
        return false;
    }
    admission.refreshChanged.wait(lock, [&] {
        return admission.refreshDepth == 0 && admission.recoveryQueue.empty();
    });
    return true;
}

void App::beginAtomicPresentationMutationTarget(Document& document)
{
    beginMutationTarget(document, false, false);
}

void App::endAtomicPresentationMutationTarget(const Document& document) noexcept
{
    endMutationTarget(document, false, false);
}

bool App::atomicPresentationMutationAdmissionHeldFor(const Document& document) noexcept
{
    try {
        auto& admission = atomicPresentationMutationAdmission();
        std::lock_guard lock(admission.mutex);
        return admission.target == &document && mutationTargetDepth(admission) != 0;
    }
    catch (...) {
        return true;
    }
}

bool App::atomicPresentationMutationAdmissionHeldByOtherThread(
    const Document& document) noexcept
{
    try {
        auto& admission = atomicPresentationMutationAdmission();
        std::lock_guard lock(admission.mutex);
        return admission.target == &document && mutationTargetDepth(admission) != 0
            && admission.owner != std::this_thread::get_id();
    }
    catch (...) {
        return true;
    }
}

bool App::atomicPresentationMutationAdmissionActive() noexcept
{
    try {
        auto& admission = atomicPresentationMutationAdmission();
        std::lock_guard lock(admission.mutex);
        return admission.target != nullptr;
    }
    catch (...) {
        return true;
    }
}

bool App::documentCloseAllowedByAtomicPresentationAdmission(const Document& document)
{
    ScopedDocumentMutation::check(document);
    auto& admission = atomicPresentationMutationAdmission();
    std::lock_guard lock(admission.mutex);
    if (!admission.target) {
        return true;
    }
    if (admission.target == &document) {
        return false;
    }
    if (readOnlyTargetDepth(admission) != 0) {
        enforceAtomicPresentationMutationTargetLocked(admission, document);
    }
    return false;
}

void App::enforceAtomicPresentationMutationTarget(const Document& document)
{
    ScopedDocumentMutation::check(document);
    auto& admission = atomicPresentationMutationAdmission();
    std::lock_guard lock(admission.mutex);
    enforceAtomicPresentationMutationTargetLocked(admission, document);
}

void App::enforceAtomicPresentationMutationTarget(const Document* document)
{
    if (document) {
        enforceAtomicPresentationMutationTarget(*document);
    }
}

App::CollaborationPropertyMutationScope::CollaborationPropertyMutationScope(
    const Document* document)
    : _pendingWatermark(propertyMutationAdmissionThreadState().pending.size())
{
    if (document) {
        _ambient = acquirePropertySetterAdmission(*document);
        _acquired = true;
    }
}

App::CollaborationPropertyMutationScope::CollaborationPropertyMutationScope(
    const Document& document)
    : CollaborationPropertyMutationScope(&document)
{}

App::CollaborationPropertyMutationScope::~CollaborationPropertyMutationScope() noexcept
{
    auto& pending = propertyMutationAdmissionThreadState().pending;
    while (pending.size() > _pendingWatermark) {
        const auto pendingAmbient = pending.back().ambient;
        pending.pop_back();
        if (pendingAmbient) {
            releasePropertySetterAdmission(*pendingAmbient);
        }
    }
    if (_acquired) {
        releasePropertySetterAdmission(_ambient);
    }
}

App::Property::ValueChangeGuard::ValueChangeGuard(const Property& property)
    : ValueChangeGuard(&property)
{}

App::Property::ValueChangeGuard::ValueChangeGuard(const Property* property)
    : _property(property)
    , _firstSequence(propertyMutationAdmissionThreadState().nextSequence)
{
    if (_property) {
        propertyMutationAdmissionThreadState().owners.push_back(_property);
    }
}

bool App::Property::ValueChangeGuard::owns(const Property& property) noexcept
{
    const auto& owners = propertyMutationAdmissionThreadState().owners;
    return std::find(owners.begin(), owners.end(), &property) != owners.end();
}

App::Property::ValueChangeGuard::~ValueChangeGuard() noexcept
{
    if (!_property) {
        return;
    }
    auto& state = propertyMutationAdmissionThreadState();
    const auto owner = std::find(state.owners.rbegin(), state.owners.rend(), _property);
    state.owners.erase(std::next(owner).base());
    std::erase_if(state.pending, [this](const PendingPropertySpan& span) {
        if (span.property == _property && span.sequence >= _firstSequence) {
            if (span.ambient) {
                releasePropertySetterAdmission(*span.ambient);
            }
            return true;
        }
        return false;
    });
}

void App::Internal::beginPropertyValueMutationAdmission(Document* document,
                                                        const Property* property,
                                                        bool guarded)
{
    if (!document || !property) {
        return;
    }
    auto& state = propertyMutationAdmissionThreadState();
    state.pending.reserve(state.pending.size() + 1);
    auto writer = std::make_unique<PropertyWriterSpan>(document);
    std::optional<bool> ambient;
    if (guarded) {
        ambient = acquirePropertySetterAdmission(*document);
    }
    else {
        enforceAtomicPresentationMutationTarget(*document);
    }
    state.pending.push_back({property, ambient, state.nextSequence++, std::move(writer)});
}

void App::Internal::endPropertyValueMutationAdmission(const Property* property) noexcept
{
    auto& pending = propertyMutationAdmissionThreadState().pending;
    for (auto it = pending.end(); it != pending.begin();) {
        --it;
        if (it->property == property) {
            const auto ambient = it->ambient;
            pending.erase(it);
            if (ambient) {
                releasePropertySetterAdmission(*ambient);
            }
            return;
        }
    }
}

void App::Internal::endAllPropertyValueMutationAdmissions(const Property* property) noexcept
{
    auto& pending = propertyMutationAdmissionThreadState().pending;
    std::erase_if(pending, [property](const PendingPropertySpan& span) {
        if (span.property != property) {
            return false;
        }
        if (span.ambient) {
            releasePropertySetterAdmission(*span.ambient);
        }
        return true;
    });
}

bool App::Internal::callerHasAmbientPropertySetter()
{
    auto& admission = atomicPresentationMutationAdmission();
    std::lock_guard lock(admission.mutex);
    return hasCallerAmbientSetter(admission, std::this_thread::get_id());
}

App::Internal::SetterOwnerDispatchScope::SetterOwnerDispatchScope(
    const Document& document)
{
    auto& admission = atomicPresentationMutationAdmission();
    std::lock_guard lock(admission.mutex);
    const auto caller = std::this_thread::get_id();
    if (!hasCallerAmbientSetter(admission, caller)) {
        return;
    }
    admission.setterOwnerDispatches.push_back({caller, &document});
    _document = &document;
    _registered = true;
    admission.refreshChanged.notify_all();
}

App::Internal::SetterOwnerDispatchScope::~SetterOwnerDispatchScope() noexcept
{
    if (!_registered) {
        return;
    }
    auto& admission = atomicPresentationMutationAdmission();
    std::lock_guard lock(admission.mutex);
    const auto caller = std::this_thread::get_id();
    auto it = std::find_if(admission.setterOwnerDispatches.rbegin(),
                           admission.setterOwnerDispatches.rend(),
                           [&](const auto& entry) {
                               return entry.threadId == caller
                                   && entry.document == _document;
                           });
    if (it != admission.setterOwnerDispatches.rend()) {
        admission.setterOwnerDispatches.erase(std::next(it).base());
    }
}

void App::beginCollaborationReadOnlyMutationTarget(Document& document)
{
    beginMutationTarget(document, false, true);
}

void App::endCollaborationReadOnlyMutationTarget(const Document& document) noexcept
{
    endMutationTarget(document, false, true);
}

App::CollaborationPreparedMutationTargetScope::CollaborationPreparedMutationTargetScope(
    Document& document)
    : _document(&document)
{
    beginMutationTarget(document, true, false);
}

App::CollaborationPreparedMutationTargetScope::~CollaborationPreparedMutationTargetScope() noexcept
{
    if (_document) {
        endMutationTarget(*_document, true, false);
    }
}

void App::CollaborationPreparedMutationTargetAccess::begin(Document& document,
                                                           bool readOnly)
{
    beginMutationTarget(document, true, readOnly);
}

void App::CollaborationPreparedMutationTargetAccess::end(
    const Document& document,
    bool readOnly) noexcept
{
    endMutationTarget(document, true, readOnly);
}

void App::enforceCollaborationLifecycleMutationAllowed()
{
    auto& admission = atomicPresentationMutationAdmission();
    std::lock_guard lock(admission.mutex);
    if (!admission.target) {
        return;
    }
    if (readOnlyTargetDepth(admission) != 0) {
        const_cast<Document*>(admission.target)
            ->noteCollaborationReadOnlyMutationAttempt();
    }
    throw Base::RuntimeError(
        "document lifecycle changes are unavailable during the prepared commit for document '"
        + std::string(admission.target->getName())
        + "'; create or close documents before starting the commit (MCP callers should use "
          "create_document)");
}

void App::enforceCollaborationRevisionMutationAllowed()
{
    if (collaborationRevisionMutationAllowed()) {
        return;
    }
    throw Base::RuntimeError(
        "semantic revision mutation requires indexed coordinator admission during a prepared commit");
}

bool App::collaborationRevisionMutationAllowed() noexcept
{
    try {
        auto& admission = atomicPresentationMutationAdmission();
        std::lock_guard lock(admission.mutex);
        if (!admission.target) {
            return true;
        }
        if (readOnlyTargetDepth(admission) != 0) {
            const_cast<Document*>(admission.target)
                ->noteCollaborationReadOnlyMutationAttempt();
            return false;
        }
        // This ABI-preserved entry point cannot prove which document index is
        // being changed.  Fail closed throughout a prepared mutation, even
        // while the coordinator has its private indexed grant.
        return false;
    }
    catch (...) {
        // Revision publication is never required for cleanup. If process-wide
        // admission cannot be inspected, fail closed without terminating a
        // noexcept reservation/destructor path.
        return false;
    }
}

void App::enforceCollaborationRevisionMutationAllowed(
    const DocumentRevisionIndex& index)
{
    if (collaborationRevisionMutationAllowed(index)) {
        return;
    }
    throw Base::RuntimeError(
        "semantic revision mutation is unavailable during a prepared commit");
}

bool App::collaborationRevisionMutationAllowed(
    const DocumentRevisionIndex& index) noexcept
{
    try {
        auto& admission = atomicPresentationMutationAdmission();
        std::lock_guard lock(admission.mutex);
        return revisionMutationAllowedLocked(admission, index);
    }
    catch (...) {
        return false;
    }
}

App::CollaborationRevisionMutationAdmissionLease::
    CollaborationRevisionMutationAdmissionLease(
        const DocumentRevisionIndex& index)
    : _lock(atomicPresentationMutationAdmission().mutex)
{
    auto& admission = atomicPresentationMutationAdmission();
    if (!revisionMutationAllowedLocked(admission, index)) {
        throw Base::RuntimeError(
            "semantic revision mutation is unavailable during a prepared commit");
    }
}

App::CollaborationRevisionMutationAdmissionLease::~CollaborationRevisionMutationAdmissionLease()
    noexcept = default;

App::CollaborationRevisionMutationGrant::CollaborationRevisionMutationGrant(
    const DocumentRevisionIndex& index) noexcept
    : _index(&index)
{
    // Construction is coordinator-private and performs no locking or
    // allocation, which keeps the post-native-commit publication path
    // noexcept.  Process target/index/owner admission is still verified by
    // collaborationRevisionMutationAllowed() at the actual index operation.
    if ((coordinatorRevisionGrantIndex && coordinatorRevisionGrantIndex != &index)
        || coordinatorRevisionGrantDepth == std::numeric_limits<unsigned int>::max()) {
        std::terminate();
    }
    coordinatorRevisionGrantIndex = &index;
    ++coordinatorRevisionGrantDepth;
}

App::CollaborationRevisionMutationGrant::~CollaborationRevisionMutationGrant() noexcept
{
    if (!_index) {
        return;
    }
    if (coordinatorRevisionGrantIndex != _index
        || coordinatorRevisionGrantDepth == 0) {
        std::terminate();
    }
    --coordinatorRevisionGrantDepth;
    if (coordinatorRevisionGrantDepth == 0) {
        coordinatorRevisionGrantIndex = nullptr;
    }
}

App::MutationRevisionEffects App::classifyMutation(const MutationClassificationInput& input)
{
    switch (input.source) {
        case CollaborationMutationSource::PropertyValue:
            if (input.mutationKind != MutationKind::PropertyWrite || !isStrictObjectSite(input)) {
                return unknownMutation();
            }
            switch (input.propertyFamily) {
                case CollaborationPropertyFamily::ModelValue:
                    if (input.propertyName.empty()) {
                        return unknownMutation();
                    }
                    // App::DocumentObject::Visibility is deliberately shared
                    // presentation state. Gui publishes its provider revision;
                    // it must not enter the App model revision stream.
                    if (input.propertyName == "Visibility") {
                        return {};
                    }
                    return canonicalEffects(
                        {objectEffect(DocumentRevisionKey::objectProperty(
                                          input.objectName, input.propertyName),
                                      input)});
                case CollaborationPropertyFamily::Link:
                    return canonicalEffects({
                        objectEffect(DocumentRevisionKey::objectStructure(input.objectName), input),
                        {DocumentRevisionKey::documentStructure(), std::nullopt},
                    });
                case CollaborationPropertyFamily::NotApplicable:
                case CollaborationPropertyFamily::Unknown:
                    return unknownMutation();
            }
            return unknownMutation();

        case CollaborationMutationSource::PropertyStatus:
            if (input.mutationKind == MutationKind::StructuralProperty
                && input.propertyFamily == CollaborationPropertyFamily::NotApplicable) {
                if (isStrictObjectSite(input)) {
                    return canonicalEffects({
                        objectEffect(DocumentRevisionKey::objectStructure(input.objectName), input),
                    });
                }
                if (isStrictDocumentSite(input)) {
                    return canonicalEffects(
                        {{DocumentRevisionKey::documentStructure(), std::nullopt}});
                }
            }
            return unknownMutation();

        case CollaborationMutationSource::DynamicPropertySchema:
            if (input.mutationKind != MutationKind::StructuralProperty
                || input.propertyFamily != CollaborationPropertyFamily::NotApplicable) {
                return unknownMutation();
            }
            if (isStrictObjectSite(input)) {
                return canonicalEffects({
                    objectEffect(DocumentRevisionKey::objectStructure(input.objectName), input),
                });
            }
            if (isStrictDocumentSite(input)) {
                return canonicalEffects(
                    {{DocumentRevisionKey::documentStructure(), std::nullopt}});
            }
            return unknownMutation();

        case CollaborationMutationSource::ObjectAddition:
        case CollaborationMutationSource::ObjectRemoval: {
            const MutationKind expectedKind =
                input.source == CollaborationMutationSource::ObjectAddition
                ? MutationKind::AddObject
                : MutationKind::RemoveObject;
            if (input.mutationKind != expectedKind
                || input.propertyFamily != CollaborationPropertyFamily::NotApplicable
                || !isStrictObjectSite(input)) {
                return unknownMutation();
            }
            return canonicalEffects({
                objectEffect(DocumentRevisionKey::objectExistence(input.objectName), input),
                {DocumentRevisionKey::documentStructure(), std::nullopt},
            });
        }

        case CollaborationMutationSource::Unknown:
            return unknownMutation();
    }
    return unknownMutation();
}

App::Internal::LabelReferenceMutationTarget::LabelReferenceMutationTarget(
    Document& source, Document& dependent)
    : previous(&source)
{
    auto& admission = atomicPresentationMutationAdmission();
    std::lock_guard lock(admission.mutex);
    if (admission.target != &source || admission.owner != std::this_thread::get_id()
        || admission.preparedDepth == 0 || readOnlyTargetDepth(admission) != 0) {
        throw Base::RuntimeError("label reference updates require the prepared mutation owner");
    }
    admission.target = &dependent;
    admission.targetRevisionIndex = &dependent.collaborationRevisions();
}

App::Internal::LabelReferenceMutationTarget::~LabelReferenceMutationTarget()
{
    auto& admission = atomicPresentationMutationAdmission();
    std::lock_guard lock(admission.mutex);
    admission.target = previous;
    admission.targetRevisionIndex = &previous->collaborationRevisions();
}

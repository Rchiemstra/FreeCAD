// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once

#include "DocumentRevisionIndex.h"
#include "MutationKind.h"

#include <FCGlobal.h>
#include <Base/Exception.h>

#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace App
{
namespace Internal
{
class PreparedLabelReferenceUpdates;
}

#if defined(FREECAD_DOCUMENTFILEWRITER_TEST_API)
namespace Internal
{
AppExport void setAdmissionBlockedHookForTesting(void (*hook)()) noexcept;
}
#endif

class Document;
class DocumentCommitCoordinator;
class Property;
class PropertyContainer;

/**
 * Index-lock-ordered admission lease for direct revision mutations.
 *
 * Only DocumentRevisionIndex can construct it. Holding the process admission
 * mutex from the final authorization check through the indexed state change
 * closes the check/lock race with prepared-target activation.
 */
class AppExport CollaborationRevisionMutationAdmissionLease final
{
public:
    CollaborationRevisionMutationAdmissionLease(
        const CollaborationRevisionMutationAdmissionLease&) = delete;
    CollaborationRevisionMutationAdmissionLease& operator=(
        const CollaborationRevisionMutationAdmissionLease&) = delete;
    ~CollaborationRevisionMutationAdmissionLease() noexcept;

private:
    friend class DocumentRevisionIndex;

    explicit CollaborationRevisionMutationAdmissionLease(
        const DocumentRevisionIndex& index);

    std::unique_lock<std::mutex> _lock;
};

/**
 * Nonblocking reservation for idle live presentation refresh.
 *
 * A successful reservation keeps new mutation-target admission out until the
 * scope ends, without holding the admission mutex across provider callbacks.
 * Reservations may nest on the same thread, independently of mutation-target
 * depths. Callers must defer refresh when acquired() is false.
 */
class AppExport LivePresentationRefreshScope final
{
public:
    LivePresentationRefreshScope() noexcept;
    LivePresentationRefreshScope(const LivePresentationRefreshScope&) = delete;
    LivePresentationRefreshScope& operator=(const LivePresentationRefreshScope&) = delete;
    ~LivePresentationRefreshScope() noexcept;

    [[nodiscard]] bool acquired() const noexcept
    {
        return _acquired;
    }

private:
    bool _acquired {false};
};

/**
 * Nonblocking lease for a foreign recompute touch.
 *
 * Acquired only while no mutation target, refresh, or recovery admission is
 * active. Otherwise \p retry is queued and run once those blockers clear.
 * The retry must only repost work; it must not touch a document inline.
 */
class AppExport CollaborationExternalTouchLease
{
public:
    explicit CollaborationExternalTouchLease(std::function<void()> retry = {});
    CollaborationExternalTouchLease(const CollaborationExternalTouchLease&) = delete;
    CollaborationExternalTouchLease& operator=(const CollaborationExternalTouchLease&) = delete;
    ~CollaborationExternalTouchLease() noexcept;

    [[nodiscard]] bool acquired() const noexcept
    {
        return _acquired;
    }

private:
    bool _acquired {false};
};

/** Admission refused before a prepared operation can start applying. */
class AppExport LivePresentationRefreshInProgress final: public Base::RuntimeError
{
public:
    explicit LivePresentationRefreshInProgress(bool deferrable);

    [[nodiscard]] bool deferrable() const noexcept
    {
        return _deferrable;
    }

private:
    bool _deferrable;
};

/**
 * Wait for a foreign refresh with the GIL released. The caller must hold no
 * document locks. Returns false on the GUI/refresh thread, where waiting would
 * prevent the reservation from ending. A resumed commit must revalidate its
 * retained prepared edit before attempting admission again.
 */
[[nodiscard]] AppExport bool waitForLivePresentationRefresh();

/**
 * Unforgeable process-target ownership used by the native commit coordinator.
 *
 * The legacy begin/end functions below remain ABI compatible, but their
 * nesting is accounted independently and therefore cannot release this scope.
 */
class AppExport CollaborationPreparedMutationTargetScope final
{
public:
    CollaborationPreparedMutationTargetScope(
        const CollaborationPreparedMutationTargetScope&) = delete;
    CollaborationPreparedMutationTargetScope& operator=(
        const CollaborationPreparedMutationTargetScope&) = delete;
    ~CollaborationPreparedMutationTargetScope() noexcept;

private:
    friend class DocumentCommitCoordinator;

    explicit CollaborationPreparedMutationTargetScope(Document& document);

    Document* _document {nullptr};
};

/** Private bridge used by Document's token-owned compatibility audits. */
class AppExport CollaborationPreparedMutationTargetAccess final
{
private:
    friend class Document;

    static void begin(Document& document, bool readOnly);
    static void end(const Document& document, bool readOnly) noexcept;
};

/** Resolve the document that owns a mutation funnel's property container. */
[[nodiscard]] AppExport Document*
documentFromPropertyContainer(const PropertyContainer* container);

/**
 * Bind and enforce the document and owner thread targeted by one atomic
 * presentation callback. Admission is process-scoped, so a joined worker
 * cannot escape the boundary through otherwise-empty thread-local state.
 *
 * This is a collaboration-integrity guard, not document mutation authority.
 * It survives retirement of the legacy MCP owner/capability gate so a callback
 * still cannot write through a second document.
 */
AppExport void beginAtomicPresentationMutationTarget(Document& document);
AppExport void endAtomicPresentationMutationTarget(const Document& document) noexcept;
AppExport void enforceAtomicPresentationMutationTarget(const Document& document);
AppExport void enforceAtomicPresentationMutationTarget(const Document* document);

/**
 * Process-scoped admission lease for an active property mutation span.
 *
 * Acquiring this scope enforces atomic presentation mutation target admission
 * and prevents foreign mutation targets from starting until the mutation and
 * its revision publication finish. On destruction, it also unwinds any
 * unbalanced value-mutation spans opened inside its dynamic extent.
 */
class AppExport CollaborationPropertyMutationScope final
{
public:
    explicit CollaborationPropertyMutationScope(const Document* document);
    explicit CollaborationPropertyMutationScope(const Document& document);
    CollaborationPropertyMutationScope(const CollaborationPropertyMutationScope&) = delete;
    CollaborationPropertyMutationScope& operator=(
        const CollaborationPropertyMutationScope&) = delete;
    ~CollaborationPropertyMutationScope() noexcept;

private:
    std::size_t _pendingWatermark {0};
    bool _acquired {false};
    bool _ambient {false};
};

namespace Internal
{
AppExport void beginPropertyValueMutationAdmission(Document* document,
                                                   const Property* property,
                                                   bool guarded);
AppExport void endPropertyValueMutationAdmission(const Property* property) noexcept;
AppExport void endAllPropertyValueMutationAdmissions(const Property* property) noexcept;

/** Whether the calling thread currently holds an ambient property setter. */
[[nodiscard]] AppExport bool callerHasAmbientPropertySetter();

/**
 * Marks a thread holding an ambient property setter span as waiting for the
 * document owner to run synchronous work (for example a nested recompute).
 * While that wait is registered, the owner may service the setter's target
 * without draining the span that is itself blocked on the owner.
 */
class AppExport SetterOwnerDispatchScope final
{
public:
    explicit SetterOwnerDispatchScope(const Document& document);
    SetterOwnerDispatchScope(const SetterOwnerDispatchScope&) = delete;
    SetterOwnerDispatchScope& operator=(const SetterOwnerDispatchScope&) = delete;
    ~SetterOwnerDispatchScope() noexcept;

private:
    const Document* _document {nullptr};
    bool _registered {false};
};
}  // namespace Internal
/** True while a mutation target is bound to \p document in this process. */
[[nodiscard]] AppExport bool atomicPresentationMutationAdmissionHeldFor(
    const Document& document) noexcept;
/** True when admission targets \p document on a thread other than the caller. */
[[nodiscard]] AppExport bool atomicPresentationMutationAdmissionHeldByOtherThread(
    const Document& document) noexcept;
/** True while any document holds admission, i.e. enforcement may throw. */
[[nodiscard]] AppExport bool atomicPresentationMutationAdmissionActive() noexcept;
/**
 * Non-throwing close admission check for the process-scoped atomic
 * presentation callback target. Returns false while any target is active so a
 * deferred close can wait for the callback's real end notification.
 */
[[nodiscard]] AppExport bool documentCloseAllowedByAtomicPresentationAdmission(
    const Document& document);

/** Nest a read-only validation callback on the current mutation target. */
AppExport void beginCollaborationReadOnlyMutationTarget(Document& document);
AppExport void endCollaborationReadOnlyMutationTarget(const Document& document) noexcept;

/** Reject application-wide lifecycle state changes while a commit target is bound. */
AppExport void enforceCollaborationLifecycleMutationAllowed();

/**
 * Reject direct semantic-revision publication while a prepared mutation owns
 * the process.  The legacy no-index entry points deliberately fail closed
 * during that boundary; new callers must identify the index they intend to
 * mutate.
 */
AppExport void enforceCollaborationRevisionMutationAllowed();
[[nodiscard]] AppExport bool collaborationRevisionMutationAllowed() noexcept;
AppExport void enforceCollaborationRevisionMutationAllowed(
    const DocumentRevisionIndex& index);
[[nodiscard]] AppExport bool collaborationRevisionMutationAllowed(
    const DocumentRevisionIndex& index) noexcept;

/**
 * Coordinator-only, effect-scoped admission for the target revision index.
 *
 * Extension callbacks cannot construct this scope.  The coordinator opens it
 * only while reserving or publishing its already-validated target revision
 * effects; it is never live during apply, recompute, or postcondition code.
 */
class AppExport CollaborationRevisionMutationGrant final
{
public:
    CollaborationRevisionMutationGrant(const CollaborationRevisionMutationGrant&) = delete;
    CollaborationRevisionMutationGrant& operator=(
        const CollaborationRevisionMutationGrant&) = delete;
    ~CollaborationRevisionMutationGrant() noexcept;

private:
    friend class DocumentCommitCoordinator;
    friend class Internal::PreparedLabelReferenceUpdates;

    explicit CollaborationRevisionMutationGrant(
        const DocumentRevisionIndex& index) noexcept;

    const DocumentRevisionIndex* _index {nullptr};
};

/** The post-change funnel that observed a compatibility mutation. */
enum class CollaborationMutationSource
{
    PropertyValue,
    PropertyStatus,
    DynamicPropertySchema,
    ObjectAddition,
    ObjectRemoval,
    Unknown
};

/** A deliberately coarse property family used to reject unsupported value semantics. */
enum class CollaborationPropertyFamily
{
    NotApplicable,
    ModelValue,
    Link,
    Unknown
};

/** The scope of the PropertyContainer at the mutation funnel. */
enum class CollaborationContainerKind
{
    DocumentObject,
    Document,
    Unknown
};

/**
 * Pointer-free description of one completed local mutation.
 *
 * Callers derive these values while they have access to the live mutation site. The classifier
 * neither retains nor resolves live objects. Object-scoped sites require both objectName and a
 * non-empty stableObjectIdentity; document-scoped sites require neither.
 */
struct AppExport MutationClassificationInput
{
    CollaborationMutationSource source {CollaborationMutationSource::Unknown};
    MutationKind mutationKind {MutationKind::PropertyWrite};
    CollaborationPropertyFamily propertyFamily {CollaborationPropertyFamily::Unknown};
    CollaborationContainerKind containerKind {CollaborationContainerKind::Unknown};
    std::string objectName;
    std::optional<std::string> stableObjectIdentity;
    /** Separate scalar; never concatenate it with objectName. */
    std::string propertyName;
};

using MutationRevisionEffects = std::vector<DocumentRevisionPublicationRequest>;

/**
 * Return the smallest revision-effect set proven by the supplied mutation site.
 *
 * An unrecognized or internally inconsistent description always returns the document wildcard.
 * This function is deterministic and has no document mutation, locking, or publication effects.
 */
[[nodiscard]] AppExport MutationRevisionEffects
classifyMutation(const MutationClassificationInput& input);

}  // namespace App

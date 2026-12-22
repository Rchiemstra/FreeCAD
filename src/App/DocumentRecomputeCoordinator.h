// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once

#include "CollaborativeOperationRegistry.h"
#include "DocumentRevisionIndex.h"
#include "PreparedEditExecutor.h"

#include <FCGlobal.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace App
{

class DocumentCollaborationService;
class RecomputeHandle;

namespace Internal
{
class DocumentRecomputeCoordinatorTestAccess;
}

using DocumentRecomputeId = std::uint64_t;

enum class DocumentRecomputeState
{
    Running,
    Cancelling,
    Completed,
    PartialFailure,
    Cancelled
};

enum class DocumentRecomputeFeatureState
{
    Waiting,
    Preparing,
    Committing,
    Committed,
    Stale,
    Failed,
    Blocked,
    Cancelling,
    Cancelled
};

/** One pointer-free feature operation in a detached recompute plan. */
struct AppExport DocumentRecomputeFeatureRequest
{
    std::string featureId;
    std::vector<std::string> dependencies;
    std::string operationId;
    CollaborativeOperationIntent intent;
    std::string provenance;
    /** This node's feature code may run live on the thread that polls the
     *  handle, rather than detached. An upper bound: a node that turns out to
     *  be bookkeeping-only settles without executing at all, which the
     *  snapshot's `executed` flag reports afterwards. */
    bool ownerThreadExecution {false};
};

/**
 * Immutable dependency graph submitted to one document-owned coordinator.
 *
 * A non-empty coalescing key identifies an identical active plan. Reusing a
 * key for a different active plan is rejected instead of silently discarding
 * intent.
 */
struct AppExport DocumentRecomputeRequest
{
    std::vector<DocumentRecomputeFeatureRequest> features;
    std::string coalescingKey;
    /** Capture only one ready node at a time so each node observes prior commits. */
    bool refreshRevisionFenceAfterEachCommit {false};
    /** Optional command-wide expected revisions applied to every node commit. */
    std::vector<DocumentRevisionObservation> expectedRevisions;
};

struct AppExport DocumentRecomputeFeatureSnapshot
{
    std::string featureId;
    DocumentRecomputeFeatureState state {DocumentRecomputeFeatureState::Waiting};
    std::string diagnostic;
    /** False when the node settled without running the feature's execute(). */
    bool executed {true};
    /** See DocumentRecomputeFeatureRequest::ownerThreadExecution. When true,
     *  a status() or wait() call on this plan may run this feature's execute()
     *  synchronously on the calling thread, and wait()'s timeout does not
     *  bound that execution. */
    bool ownerThreadExecution {false};
    /** Revision conflicts that refused this node's commit. */
    std::vector<DocumentRevisionConflict> conflicts;
};

/** Copyable, pointer-free observation of a recompute plan. */
struct AppExport DocumentRecomputeSnapshot
{
    DocumentRecomputeId id {0};
    DocumentRecomputeState state {DocumentRecomputeState::Running};
    std::size_t completedFeatures {0};
    std::size_t failedFeatures {0};
    std::size_t totalFeatures {0};
    double progress {0.0};
    std::string diagnostic;
    std::vector<DocumentRecomputeFeatureSnapshot> features;
    /** Nodes whose execute() may run live on the polling thread. Non-zero
     *  means wait(timeout) is not a bounded-latency call. */
    std::size_t ownerThreadFeatures {0};
    /** Revision conflicts observed on failed node commits. */
    std::vector<DocumentRevisionConflict> conflicts;

    [[nodiscard]] bool terminal() const noexcept
    {
        return state == DocumentRecomputeState::Completed
            || state == DocumentRecomputeState::PartialFailure
            || state == DocumentRecomputeState::Cancelled;
    }
};

/**
 * Per-document scheduler for dependency-ordered detached recompute work.
 *
 * The coordinator owns no live Document or DocumentObject pointer. Trusted
 * DCS adapters capture immutable inputs, detached executors produce operation
 * payloads, and DCS/DCC alone revalidate and commit on the document thread.
 * poll() advances ready work and is intentionally owner-thread driven; the
 * compatibility and asynchronous facades that drive it are added in CC-WP12.
 */
class AppExport DocumentRecomputeCoordinator
{
public:
    explicit DocumentRecomputeCoordinator(DocumentCollaborationService& service);
    ~DocumentRecomputeCoordinator();

    DocumentRecomputeCoordinator(const DocumentRecomputeCoordinator&) = delete;
    DocumentRecomputeCoordinator& operator=(const DocumentRecomputeCoordinator&) = delete;

    [[nodiscard]] DocumentRecomputeId submit(
        DocumentRecomputeRequest request,
        DocumentRecomputeId admissionId = 0);
    [[nodiscard]] bool poll(DocumentRecomputeId id);
    [[nodiscard]] bool cancel(DocumentRecomputeId id,
                              std::string reason = "recompute cancelled by caller");
    [[nodiscard]] std::optional<DocumentRecomputeSnapshot> status(
        DocumentRecomputeId id) const;
    [[nodiscard]] bool hasPendingWork() const;
    [[nodiscard]] bool hasUnresolvedWork() const;

private:
    friend class RecomputeHandle;
    friend class DocumentExecutionLane;
    friend class Internal::DocumentRecomputeCoordinatorTestAccess;

    // Null in production. Observe the actual lock at the ID access without
    // acquiring it; tests must not re-enter the coordinator from this hook.
    using IdAllocationTestHook = void (*)(
        const DocumentRecomputeCoordinator&,
        const std::unique_lock<std::mutex>&,
        DocumentRecomputeId);
    static std::atomic<IdAllocationTestHook> _idAllocationTestHook;

    /** Reserve one coordinator id before owner-thread submit binds a job. */
    [[nodiscard]] DocumentRecomputeId reserveAdmissionId();

    struct Job;

    // Caller holds _stateMutex. Throws when the key names a different active plan.
    [[nodiscard]] std::optional<DocumentRecomputeId> matchingActivePlan(
        const DocumentRecomputeRequest& request,
        const std::string& signature) const;
    void scheduleReady(DocumentRecomputeId id);
    void finalizeIfTerminal(DocumentRecomputeId id);
    [[nodiscard]] std::optional<DocumentRecomputeSnapshot> statusLocked(
        DocumentRecomputeId id) const;
    [[nodiscard]] bool claimPresentationFinalization(DocumentRecomputeId id);

    DocumentCollaborationService& _service;
    mutable std::recursive_mutex _operationMutex;
    mutable std::mutex _stateMutex;
    std::map<DocumentRecomputeId, std::unique_ptr<Job>> _jobs;
    std::set<std::string> _unresolvedFeatures;
    DocumentRecomputeId _nextId {1};
    bool _operationActive {false};
};

}  // namespace App

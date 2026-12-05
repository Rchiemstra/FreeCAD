// SPDX-License-Identifier: LGPL-2.1-or-later

#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include <App/CollaborationRegistry.h>
#include <App/DepEdge.h>
#include <FCGlobal.h>

namespace App
{
class DocumentObject;
class PropertyLink;
}

namespace App::Internal
{

struct CollaborationServiceLifetimeGate;

// Identity checked by deferred external recompute. Resetting this leaves the
// adjacency vectors intact, so detaching an object does not drop its backlinks.
struct RecomputeBacklinkBinding
{
    std::weak_ptr<CollaborationServiceLifetimeGate> lifetimeGate;
    DocumentInstanceId documentInstanceId {0};
    long objectId {0};
    std::uint64_t attachmentId {0};
};

// An object owns its token even when it is detached for undo. Backlinks only
// hold weak references, so capturing one needs no access to the foreign object.
// The four vectors are the only storage for in-list adjacency. `attached` is
// safe to read for documents that have no execution lane.
struct RecomputeBacklinkTarget
{
    RecomputeBacklinkBinding binding;
    bool attached {false};
    std::vector<DocumentObject*> inList;
    std::vector<DepEdge> inListProp;
    std::vector<std::weak_ptr<RecomputeBacklinkTarget>> recomputeBacklinks;
    std::vector<std::weak_ptr<RecomputeBacklinkTarget>> recomputePropertyBacklinks;
};

// Protects backlinks, attachment identities and outgoing link storage read by
// recompute planning. Release it before dereferencing targets or notifying observers.
AppExport std::mutex& recomputeBacklinkMutex() noexcept;

// Indexed by address so an outgoing pointer can be resolved without calling
// through it. Entries are published and retired with the object's attachment.
std::unordered_map<const DocumentObject*, std::weak_ptr<RecomputeBacklinkTarget>>& recomputeAttachedObjects();

struct RecomputeOutgoingEdge
{
    DocumentObject* object;
    RecomputeBacklinkBinding binding;
    std::string property;
};

std::vector<RecomputeOutgoingEdge> snapshotRecomputeOutgoing(
    const DocumentObject& object,
    bool fineGrained
);


using AdmitRecomputeDependency = std::function<bool(const RecomputeOutgoingEdge&)>;
bool mustRecomputeWithLinkAdmission(const DocumentObject& object, const AdmitRecomputeDependency& admit);
// A disengaged result means the caller is outside async feature selection.
std::optional<short> recomputeLinkMustExecute(const PropertyLink* property);

// The snapshot reports both ends of its capture under the mutex. Retirement
// reports the actual write lock's acquisition and any contention it encounters.
enum class OutgoingSnapshotStage
{
    Begin,
    Captured
};
enum class OutgoingRetirementKind
{
    LinkTarget,
    ContainerDependencies
};
enum class OutgoingRetirementStage
{
    BeforeLock,
    Contended,
    Acquired
};
using OutgoingSnapshotTestHook = void (*)(const DocumentObject*, OutgoingSnapshotStage);
using OutgoingRetirementTestHook
    = void (*)(const DocumentObject*, OutgoingRetirementKind, OutgoingRetirementStage);
using InListExAdjacencyTestHook = void (*)(const DocumentObject&);
using InListExPropAdjacencyTestHook = void (*)();
using DocumentObjectPointerTestHook = void (*)(const DocumentObject*);

AppExport std::atomic<OutgoingSnapshotTestHook>& outgoingSnapshotTestHook() noexcept;
AppExport std::atomic<OutgoingRetirementTestHook>& outgoingRetirementTestHook() noexcept;
AppExport std::atomic<InListExAdjacencyTestHook>& inListExAdjacencyTestHook() noexcept;
AppExport std::atomic<InListExPropAdjacencyTestHook>& inListExPropAdjacencyTestHook() noexcept;
AppExport std::atomic<DocumentObjectPointerTestHook>& documentObjectGetDocumentTestHook() noexcept;

}  // namespace App::Internal

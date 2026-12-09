// SPDX-License-Identifier: LGPL-2.1-or-later

#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <vector>

#include <App/CollaborationRegistry.h>
#include <App/DepEdge.h>
#include <FCGlobal.h>

namespace App
{
class DocumentObject;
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

// Protects the backlink vectors, their parallel tokens, the binding, and
// `attached`. Never dereference a document or run observers while holding this
// mutex.
AppExport std::mutex& recomputeBacklinkMutex() noexcept;

// Test seams. The hooks run while recomputeBacklinkMutex() is held, at the
// first adjacency read, so a writer can observe that it is excluded.
using InListExAdjacencyTestHook = void (*)(const DocumentObject&);
using InListExPropAdjacencyTestHook = void (*)();
using DocumentObjectPointerTestHook = void (*)(const DocumentObject*);

AppExport std::atomic<InListExAdjacencyTestHook>& inListExAdjacencyTestHook() noexcept;
AppExport std::atomic<InListExPropAdjacencyTestHook>& inListExPropAdjacencyTestHook() noexcept;
AppExport std::atomic<DocumentObjectPointerTestHook>& documentObjectGetDocumentTestHook() noexcept;

}  // namespace App::Internal

// SPDX-License-Identifier: LGPL-2.1-or-later

#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <vector>

#include <App/DepEdge.h>
#include <App/CollaborationRegistry.h>
#include <FCGlobal.h>

namespace App
{
class Document;
class DocumentObject;
class PropertyLinkBase;
}

namespace App::Internal
{

struct CollaborationServiceLifetimeGate;
struct RecomputeBacklinkTarget;

struct RecomputeBacklink
{
    std::weak_ptr<RecomputeBacklinkTarget> dependent;
    const PropertyLinkBase* property {nullptr};
};

// An object owns its token for its whole lifetime. Backlinks only hold weak
// references, so a reader can decide whether a dependent is still attached
// without dereferencing a foreign DocumentObject.
//
// The adjacency vectors and their parallel token vectors are the only storage
// for in-list adjacency. They are protected by recomputeBacklinkMutex().
struct RecomputeBacklinkTarget
{
    std::weak_ptr<CollaborationServiceLifetimeGate> lifetimeGate;
    DocumentInstanceId documentInstanceId {0};
    long objectId {0};
    std::uint64_t attachmentId {0};

    // Must be called under recomputeBacklinkMutex; preserve adjacency for undo.
    void clearBinding() noexcept
    {
        lifetimeGate.reset();
        documentInstanceId = 0;
        objectId = 0;
        attachmentId = 0;
    }
    bool attached {false};
    Document* ownerDocument {nullptr};
    DocumentObject* object {nullptr};
    // Sources aligned with the owning object's cached out-list rows.
    std::vector<const PropertyLinkBase*> outListSources;
    std::vector<const PropertyLinkBase*> outListPropSources;
    std::vector<DocumentObject*> inList;
    std::vector<DepEdge> inListProp;
    std::vector<RecomputeBacklink> recomputeBacklinks;
    std::vector<RecomputeBacklink> recomputePropertyBacklinks;
};

// Protects the backlink vectors, their parallel tokens, and `attached`.
// Never dereference a document or run observers while holding this mutex.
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

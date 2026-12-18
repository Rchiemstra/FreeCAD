// SPDX-License-Identifier: LGPL-2.1-or-later

#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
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
    // Source classification captured with the direct backlink.
    bool sourceIsLink {false};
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
    // Call while holding recomputeBacklinkMutex.
    void removeBacklinkLocked(const DocumentObject* source);
    void removePropertyBacklinkLocked(const DepEdge& edge);

    bool attached {false};
    bool xlinkRetiring {false};
    std::size_t xlinkReaders {0};
    // Mirrors the source object's GroupExtension classification; updated
    // under recomputeBacklinkMutex when extensions are registered or replaced.
    bool hasGroupExtension {false};
    // Borrowed from a document map key or an active deletion notification.
    // Copy under recomputeBacklinkMutex before the referenced storage is retired.
    const std::string* nameInDocument {nullptr};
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

struct RecomputeObjectAttachment
{
    std::weak_ptr<RecomputeBacklinkTarget> target;
    std::weak_ptr<CollaborationServiceLifetimeGate> lifetimeGate;
    const Document* ownerDocument;
    std::uint64_t incarnation;
};

// Register and withdraw under the backlink mutex. A lookup makes a value
// snapshot from an opaque address and must precede any endpoint dereference.
void publishRecomputeObjectAttachment(const std::shared_ptr<RecomputeBacklinkTarget>& target);
void withdrawRecomputeObjectAttachment(const RecomputeBacklinkTarget& target) noexcept;
std::optional<RecomputeObjectAttachment>
recomputeObjectAttachment(const DocumentObject* object);

// The caller holds recomputeBacklinkMutex when reading attachment metadata.
std::shared_ptr<RecomputeBacklinkTarget> lockAttachedRecomputeTargetLocked(
    const std::weak_ptr<RecomputeBacklinkTarget>& binding) noexcept;
std::shared_ptr<RecomputeBacklinkTarget> lockRecomputeBindingLocked(
    const std::weak_ptr<RecomputeBacklinkTarget>& binding, std::uint64_t incarnation) noexcept;

// The caller holds recomputeBacklinkMutex and retains the expected document.
// A retiring target can still have this identity. Callers decide whether to
// report that state or skip it.
AppExport std::shared_ptr<RecomputeBacklinkTarget> resolveRecomputeAttachmentLocked(
    const RecomputeObjectAttachment& attachment, const Document& owner,
    const DocumentObject* object) noexcept;

// The caller holds recomputeBacklinkMutex and passes a resolved attachment or nullptr.
AppExport bool isReadableXLinkAttachmentLocked(const RecomputeBacklinkTarget* target) noexcept;
std::size_t recomputeObjectAttachmentCount();

// Test seams. The hooks run while recomputeBacklinkMutex() is held, at the
// first adjacency read, so a writer can observe that it is excluded.
using InListExAdjacencyTestHook = void (*)(const DocumentObject&);
using InListExPropAdjacencyTestHook = void (*)();
using DocumentObjectPointerTestHook = void (*)(const DocumentObject*);

AppExport std::atomic<InListExAdjacencyTestHook>& inListExAdjacencyTestHook() noexcept;
AppExport std::atomic<InListExPropAdjacencyTestHook>& inListExPropAdjacencyTestHook() noexcept;
AppExport std::atomic<DocumentObjectPointerTestHook>& documentObjectGetDocumentTestHook() noexcept;

}  // namespace App::Internal

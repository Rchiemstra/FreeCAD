// SPDX-License-Identifier: LGPL-2.1-or-later

/***************************************************************************
 *   Copyright (c) 2002 Jürgen Riegel <juergen.riegel@web.de>              *
 *                                                                         *
 *   This file is part of the FreeCAD CAx development system.              *
 *                                                                         *
 *   This library is free software; you can redistribute it and/or         *
 *   modify it under the terms of the GNU Library General Public           *
 *   License as published by the Free Software Foundation; either          *
 *   version 2 of the License, or (at your option) any later version.      *
 *                                                                         *
 *   This library  is distributed in the hope that it will be useful,      *
 *   but WITHOUT ANY WARRANTY; without even the implied warranty of        *
 *   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the         *
 *   GNU Library General Public License for more details.                  *
 *                                                                         *
 *   You should have received a copy of the GNU Library General Public     *
 *   License along with this library; see the file COPYING.LIB. If not,    *
 *   write to the Free Software Foundation, Inc., 59 Temple Place,         *
 *   Suite 330, Boston, MA  02111-1307, USA                                *
 *                                                                         *
 ***************************************************************************/

#pragma once

#ifdef _MSC_VER
#pragma warning(disable : 4834)
#endif

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <map>
#include <list>
#include <mutex>
#include <shared_mutex>
#include <thread>
#include <string>
#include <memory>
#include <vector>
#include <unordered_map>
#include <unordered_set>
#include <optional>
#include <utility>

#include <boost/bimap.hpp>
#include <boost/graph/adjacency_list.hpp>

#include <CXX/Objects.hxx>

#include <App/DocumentObject.h>
#include <App/DocumentObserver.h>
#include <App/DocumentRevisionIndex.h>
#include <App/MainThreadSignal.h>
#include <App/StringHasher.h>
#include <App/ExportInfo.h>
#include <Base/UniqueNameManager.h>

// using VertexProperty = boost::property<boost::vertex_root_t, DocumentObject* >;
using DependencyList = boost::adjacency_list<
    boost::vecS,         // class OutEdgeListS  : a Sequence or an AssociativeContainer
    boost::vecS,         // class VertexListS   : a Sequence or a RandomAccessContainer
    boost::directedS,    // class DirectedS     : This is a directed graph
    boost::no_property,  // class VertexProperty:
    boost::no_property,  // class EdgeProperty:
    boost::no_property,  // class GraphProperty:
    boost::listS         // class EdgeListS:
    >;
using Traits = boost::graph_traits<DependencyList>;
using Vertex = Traits::vertex_descriptor;
using Edge = Traits::edge_descriptor;
using Node = std::vector<size_t>;
using Path = std::vector<size_t>;

namespace App
{
namespace Internal
{
class SpreadsheetDerivedCacheOperation;
struct CollaborationServiceLifetimeGate;
struct DocumentFileNameState;
struct RecomputeBacklinkTarget;
#if defined(FREECAD_DOCUMENTFILEWRITER_TEST_API)
// Deterministic failure injection for deferred external recompute tests.
inline std::atomic<int> failNextDeferredExternalEnqueue {0};
inline std::atomic<bool> failNextDeferredExternalExecute {false};
#endif
}
using HasherMap = boost::bimap<StringHasherRef, int>;
class Document;
class Transaction;
class DocumentCollaborationService;
class DocumentExecutionLane;
class DocumentRecomputeCoordinator;
enum class DocumentSaveIntent;
struct DocumentSaveOutcome;

enum class CollaborationDeferredNotificationKind
{
    DocumentBeforeChange,
    DocumentChanged,
    FileChangeStateChanged,
    ObjectBeforeChange,
    ObjectEarlyChanged,
    ObjectChanged,
    PropertyChanged,
    TouchedObject,
    RelabelObject,
    BeforeRecompute,
    RecomputedObject,
    Recomputed,
    OpenTransaction,
    CommitTransaction,
    AbortTransaction,
    Undo,
    Redo,
    BecameStable,
    NewObject,
    DeletedObject,
    TransactionAppendObject,
    TransactionRemoveObject,
    ActivatedObject,
    AppendDynamicProperty,
    RemoveDynamicProperty,
    RenameDynamicProperty,
    ChangePropertyEditor,
    BeforeAddingDynamicExtension,
    AddedDynamicExtension,
    ImportObjects,
    FinishRestoreObject,
    FinishImportObjects
};

struct CollaborationDeferredNotification
{
    CollaborationDeferredNotification(
        CollaborationDeferredNotificationKind kind,
        DocumentObject* object = nullptr,
        Property* property = nullptr,
        std::string text = {},
        std::vector<DocumentObject*> objects = {})
        : kind(kind)
        , object(object)
        , property(property)
        , propertyContainer(property ? property->getContainer() : nullptr)
        , text(std::move(text))
        , objects(std::move(objects))
    {}

    CollaborationDeferredNotificationKind kind;
    DocumentObject* object {nullptr};
    Property* property {nullptr};
    const PropertyContainer* propertyContainer {nullptr};
    Transaction* transaction {nullptr};
    std::string text;
    std::vector<DocumentObject*> objects;
    std::shared_ptr<Internal::CollaborationImportReplay> importReplay;
    std::shared_ptr<std::string> retainedText;
    std::shared_ptr<Property> retainedProperty;
};

struct CollaborationDeferredExternalRecompute
{
    DocumentIdentity document;
    std::weak_ptr<Internal::CollaborationServiceLifetimeGate> lifetimeGate;
    std::weak_ptr<Internal::RecomputeBacklinkTarget> object;
    long objectId {0};
    std::uint64_t attachmentId {0};
    std::vector<std::string> propertyNames;
    DocumentIdentity sourceDocument;
    std::weak_ptr<Internal::CollaborationServiceLifetimeGate> sourceLifetimeGate;
};

struct DocumentWriterGate
{
    std::mutex mutex;
    std::thread::id exclusiveOwner {};
    std::size_t activeWriterSpans {0};
};

// Pimpl class
struct DocumentP
{
    struct FileChangeTokenState
    {
        struct Channel
        {
            std::uint64_t transactional {0};
            std::uint64_t sticky {0};
        };
        Channel model;
        Channel appearance;
        Channel compatibility;
    };

    struct TransactionalFileChangeTokenState
    {
        std::uint64_t model {0};
        std::uint64_t appearance {0};
        std::uint64_t compatibility {0};
    };

    struct TransactionFileChangeState
    {
        TransactionalFileChangeTokenState before;
        TransactionalFileChangeTokenState after;
    };

    // Array to preserve the creation order of created objects
    std::vector<DocumentObject*> objectArray;
    std::unordered_set<App::DocumentObject*> touchedObjs;
    std::unordered_map<std::string, DocumentObject*> objectMap;
    // Published with the attachment token, under recomputeBacklinkMutex.
    std::map<std::string, std::weak_ptr<Internal::RecomputeBacklinkTarget>, std::less<>> xlinkTargets;
    std::size_t xlinkObjectReaders {0};
    bool clearingXLinkObjects {false};
    Base::UniqueNameManager objectNameManager;
    Base::UniqueNameManager objectLabelManager;
    std::unordered_map<long, DocumentObject*> objectIdMap;
    std::unordered_map<std::string, bool> partialLoadObjects;
    std::vector<DocumentObjectT> pendingRemove;
    std::atomic_bool pendingRemovalProcessing {false};
    long lastObjectId {};
    DocumentObject* activeObject {nullptr};
    Transaction* activeUndoTransaction {nullptr};
    /** The caller's transaction, set aside while a nested commit owns its own.
     * The nested transaction is folded into this one when it commits, so the
     * caller's edits and the commit undo as a single step. */
    Transaction* parkedNestedTransaction {nullptr};
    /** The caller's booked transaction id, set aside with it. openTransaction()
     * is lazy: it books a name and only creates the transaction on the first
     * change, so a nested commit has to set the booking aside too. */
    int parkedNestedBookedTransaction {0};
    /** The caller's in-progress file-change before/after snapshot, set aside
     * with it. Document::_openTransaction() unconditionally clears
     * activeTransactionFileChanges when the nested commit opens its own
     * transaction, so the caller's snapshot has to be parked here or it is
     * lost before the nested commit even runs. */
    std::optional<TransactionFileChangeState> parkedNestedTransactionFileChanges;
    bool nestedCommitParked {false};
    FileChangeTokenState fileChangeTokens;
    FileChangeTokenState canonicalSaveTokens;
    // The canonical savepoint belongs to both a content revision and a path.
    // FileName is intentionally transient and can be changed by legacy callers;
    // a different path must therefore never reuse the old clean savepoint.
    std::string canonicalSavePath;
    // SHA-256 of the canonical file bytes at the last restore or durable save.
    // A canonical save refuses to replace different bytes written by another
    // program instead of silently clobbering them.
    std::string canonicalFileSha256;
    // Cached metadata for the canonical bytes described by canonicalFileSha256,
    // so periodic external-change polling can skip hashing unchanged files.
    // Synchronizes canonical file identity and metadata with GUI polling.
    mutable std::mutex canonicalFileMetadataMutex;
    // Defers external-change polls until save bookkeeping has finished.
    unsigned int fileSavesInProgress {0};
    std::int64_t canonicalFileSize {-1};
    std::int64_t canonicalFileModifiedMs {-1};
    std::optional<TransactionFileChangeState> activeTransactionFileChanges;
    std::unordered_map<int, TransactionFileChangeState> transactionFileChanges;
    std::uint64_t nextFileChangeToken {1};
    ResilientMainThreadSignal<void(const Document&)> signalFileChangeStateChanged;
    ResilientMainThreadSignal<void(const Document&, const DocumentSaveOutcome&)>
        signalSaveOutcome;
    std::vector<DocumentSaveIntent> activeSaveIntents;
    bool suppressFileChangeTracking {true};
    // Save As temporarily stages document identity before serialization.  A
    // failed write must restore that identity without allowing public document
    // property observers to interrupt the physical Uid/TransientDir repair.
    bool suppressSaveBookkeepingNotifications {false};
    // Suppression is restricted to the exact identity/metadata properties
    // currently owned by save staging.  Save observers may still mutate and
    // publish arbitrary document properties while this set is populated.
    std::unordered_set<const Property*> saveBookkeepingPropertySuppression;
    bool lastCanonicalSaveFailed {false};
    // pointer to the python class
    Py::Object DocumentPythonObject;
    int iTransactionMode {0};
    bool rollback {false};
    bool undoing {false};  ///< document in the middle of undo or redo
    bool committing {false};
    bool definingTransaction {false};
    bool opentransaction {false};
    bool suppressCollaborationRevisionPublication {true};
    bool collaborationCommitNotificationBarrier {false};
    bool collaborationBoundaryConsumed {false};
    int collaborationBoundaryTransactionId {0};
    bool collaborationTransactionControlGranted {false};
    bool collaborationCompatibilityStructuralMutationGranted {false};
    bool collaborationDerivedRecomputeGranted {false};
    const Internal::SpreadsheetDerivedCacheOperation* collaborationSpreadsheetDerivedCache {nullptr};
    bool collaborationDeferredRecomputeBlocked {false};
    bool collaborationRecomputeStableNotificationDeferred {false};
    bool collaborationImportDeferralActive {false};
    std::atomic<bool> collaborationReplayingNotifications {false};
    bool collaborationCommitPoisoned {false};
    bool collaborationRollbackVerification {false};
    bool collaborationAtomicPresentationAuditActive {false};
    std::atomic_bool collaborationAtomicPresentationAuditViolated {false};
    bool collaborationAtomicPresentationAuditReadOnly {false};
    bool collaborationAtomicPresentationAuditPreparedOwner {false};
    std::vector<CollaborationAtomicPresentationWrite>
        collaborationAtomicPresentationAllowedWrites;
    std::atomic<unsigned int> collaborationLifecycleMutationBlockDepth {0};
    std::atomic<unsigned int> collaborationStableNotificationDepth {0};
    std::atomic<unsigned int> collaborationRecomputeTeardownDepth {0};
    // Shared so a stack guard can release its count even if a bug lets the
    // owning Document die first (the guard then never dereferences Document).
    std::shared_ptr<std::atomic<std::size_t>> propertyMutationFrameDepth =
        std::make_shared<std::atomic<std::size_t>>(0);
    std::shared_ptr<DocumentWriterGate> writerGate =
        std::make_shared<DocumentWriterGate>();
    std::recursive_mutex collaborationCommitMutex;
    // Serializes commit-barrier graph/dependency mutations (exclusive lock)
    // against concurrent getMutationReadiness() -> mustExecute() readers (shared lock)
    // without contending on collaborationCommitMutex or refusing concurrent readers.
    mutable std::shared_mutex documentGraphMutex;
    std::atomic<unsigned int> documentGraphWritePending {0};
    std::atomic<std::thread::id> documentGraphWriteOwner {};
    // Nested write-guard depth. Only the thread that owns the write lock touches it.
    unsigned int documentGraphWriteDepth {0};
    // Leaf mutex guarding activeUndoTransaction, mUndoTransactions, mRedoTransactions,
    // mUndoMap, mRedoMap, and Transaction::Name against concurrent GUI/readiness reads.
    // Never hold across Transaction::apply(), Transaction deletion, or signal emission.
    mutable std::mutex transactionHistoryMutex;
    std::thread::id collaborationOwnerThread {std::this_thread::get_id()};
    std::array<char, 1024> collaborationCommitPoisonDiagnostic {};
    std::shared_ptr<Internal::DocumentFileNameState> fileNameState;
    std::bitset<32> StatusBits;
    unsigned int UndoMemSize {0};
    unsigned int UndoMaxStackSize {20};
    // Close admission reads this from the GUI thread while the owner thread
    // acquires and releases it.
    std::atomic<unsigned int> TransactionLock {0};
    // Close admission reads this from the GUI thread while the owner thread
    // acquires and releases it. It is independent of TransactionLock.
    std::atomic<unsigned int> closeExclusionDepth {0};
    // Objects whose creation notification is still on the stack, with the
    // nesting depth of that notification. A reentrant removal must detach them
    // normally but defer their destruction until the outermost notification
    // returns, so observers that already hold the reference keep reading a live
    // object. Nested additions of the same object, such as an undo restoring
    // it, must not drop the outer pin early.
    std::unordered_map<const DocumentObject*, unsigned int>
        objectsDeliveringCreationNotifications;
    std::unordered_map<const DocumentObject*, std::unique_ptr<DocumentObject>>
        creationNotificationRetirements;
    // Id and name that the next transaction will take
    // as soon as there is a change to the document
    int bookedTransaction {0};

    std::string programVersion;
    mutable HasherMap hashers;
    std::multimap<const App::DocumentObject*, std::unique_ptr<App::DocumentObjectExecReturn>>
        _RecomputeLog;
    std::multimap<const App::DocumentObject*, std::unique_ptr<App::DocumentObjectExecReturn>>
        collaborationBoundaryRecomputeLog;
    ExportInfo exportInfo;
    DocumentRevisionIndex collaborationRevisions;
    std::unique_ptr<DocumentCollaborationService> collaborationService;
    std::unique_ptr<DocumentRecomputeCoordinator> recomputeCoordinator;
    std::shared_ptr<DocumentExecutionLane> executionLane;
    std::unordered_map<const DocumentObject*, std::uint64_t> collaborationObjectIdentities;
    std::unordered_map<const DocumentObject*, std::uint64_t>
        collaborationBoundaryObjectIdentities;
    struct CollaborationBoundaryObjectSchedulerState
    {
        DocumentObject* object {nullptr};
        unsigned long status {0};
        bool touched {false};
        unsigned long expressionStatus {0};
        std::unordered_set<std::string> touchedProperties;
    };
    std::vector<CollaborationBoundaryObjectSchedulerState>
        collaborationBoundaryObjectSchedulerStates;
    std::unordered_set<DocumentObject*> collaborationBoundaryTouchedObjects;
    std::vector<DocumentObject*> collaborationBoundaryObjectOrder;
    std::vector<DocumentObjectT> collaborationBoundaryPendingRemove;
    DocumentObject* collaborationBoundaryActiveObject {nullptr};
    std::unordered_set<const DocumentObject*> collaborationInitializationSuppression;
    std::unordered_set<const DocumentObject*> collaborationNewObjectStructuralSetup;
    std::unordered_set<const DocumentObject*> collaborationImportNewObjects;
    std::unordered_set<const Property*> collaborationPropertyPublicationSuppression;
    std::vector<CollaborationDeferredNotification> collaborationDeferredNotifications;
    std::vector<CollaborationDeferredExternalRecompute>
        collaborationDeferredExternalRecomputes;
    std::vector<DocumentRevisionPublicationRequest> collaborationObservedStructuralEffects;
    std::shared_ptr<Internal::CollaborationImportReplay> collaborationActiveImportReplay;
    const DocumentObject* collaborationSpreadsheetRecomputeSchemaObject {nullptr};
    // A ledger/reentry guard only. Public mutation gates must never treat this
    // as a grant; the removal handoff is a private, consumed stack value.
    const Internal::SpreadsheetCellClearOperation* collaborationSpreadsheetCellClear {nullptr};
    std::list<Transaction*> collaborationPreparedUndoSlot;
    // Membership outlives any one participant's transaction record. A member
    // is only ever resolved through its retained lifetime gate, which refuses
    // admission after the owning service is sealed for close, so a stale
    // address is never dereferenced. The recorded identity rejects a reused
    // address or a reopened document.
    struct HistoryGroupMember
    {
        Document* document;
        DocumentRevisionIdentityBinding identity;
        std::weak_ptr<Internal::CollaborationServiceLifetimeGate> lifetime;
    };
    using HistoryGroup = std::vector<HistoryGroupMember>;
    std::map<int, std::shared_ptr<const HistoryGroup>> historyGroups;
    bool collaborationHistoryChanged {false};
    // Native rollback restores transactional properties and scheduler state,
    // but document metadata and sticky dirty-state tokens remain changed.
    bool collaborationUnrecordedDocumentChange {false};
    std::array<std::uint64_t, 3> collaborationBoundaryStickyTokens {};
    bool collaborationRedoHistoryParked {false};
    std::list<Transaction*> collaborationParkedRedos;
    std::map<int, Transaction*> collaborationParkedRedoMap;

    StringHasherRef Hasher {new StringHasher};

    DocumentP();

    void addRecomputeLog(const char* why, App::DocumentObject* obj)
    {
        addRecomputeLog(new DocumentObjectExecReturn(why, obj));
    }

    void addRecomputeLog(const std::string& why, App::DocumentObject* obj)
    {
        addRecomputeLog(new DocumentObjectExecReturn(why, obj));
    }

    void addRecomputeLog(DocumentObjectExecReturn* returnCode)
    {
        if (!returnCode->Which) {
            delete returnCode;
            return;
        }
        _RecomputeLog.emplace(returnCode->Which,
                              std::unique_ptr<DocumentObjectExecReturn>(returnCode));
        returnCode->Which->setStatus(ObjectStatus::Error, true);
    }

    void clearRecomputeLog(const App::DocumentObject* obj = nullptr)
    {
        if (!obj) {
            _RecomputeLog.clear();
        }
        else {
            _RecomputeLog.erase(obj);
        }
    }

    void clearDocument()
    {
        objectLabelManager.clear();
        objectArray.clear();
        for (auto& v : objectMap) {
            v.second->setStatus(ObjectStatus::Destroy, true);
            delete (v.second);
            v.second = nullptr;
        }
        objectMap.clear();
        objectNameManager.clear();
        objectIdMap.clear();
    }

    const char* findRecomputeLog(const App::DocumentObject* obj)
    {
        auto range = _RecomputeLog.equal_range(obj);
        if (range.first == range.second) {
            return nullptr;
        }
        return (--range.second)->second->Why.c_str();
    }

    static void findAllPathsAt(const std::vector<Node>& all_nodes,
                               size_t id,
                               std::vector<Path>& all_paths,
                               Path tmp);
    std::vector<App::DocumentObject*>
    topologicalSort(const std::vector<App::DocumentObject*>& objects) const;
    static std::vector<App::DocumentObject*>
    partialTopologicalSort(const std::vector<App::DocumentObject*>& objects);
    static void checkStringHasher(const Base::XMLReader& reader);
};

}  // namespace App

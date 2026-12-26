// SPDX-License-Identifier: LGPL-2.1-or-later
// SPDX-FileCopyrightText: 2002 Jürgen Riegel
// SPDX-FileNotice: Part of the FreeCAD project.

/******************************************************************************
 *                                                                            *
 *   FreeCAD is free software: you can redistribute it and/or modify          *
 *   it under the terms of the GNU Lesser General Public License as           *
 *   published by the Free Software Foundation, either version 2.1            *
 *   of the License, or (at your option) any later version.                   *
 *                                                                            *
 *   FreeCAD is distributed in the hope that it will be useful,               *
 *   but WITHOUT ANY WARRANTY; without even the implied warranty              *
 *   of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.                  *
 *   See the GNU Lesser General Public License for more details.              *
 *                                                                            *
 *   You should have received a copy of the GNU Lesser General Public         *
 *   License along with FreeCAD. If not, see https://www.gnu.org/licenses     *
 *                                                                            *
 ******************************************************************************/

#pragma once

#include <CXX/Objects.hxx>
#include <Base/Observer.h>
#include <Base/Persistence.h>
#include <Base/Tools.h>
#include <Base/Type.h>
#include <Base/Handle.h>
#include <Base/Bitmask.h>
#include <App/MainThreadSignal.h>

#include "PropertyContainer.h"
#include "DocumentRevisionIndex.h"
#include "PropertyLinks.h"
#include "PropertyStandard.h"
#include "ExportInfo.h"
#include "TransactionDefs.h"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <vector>
#include <utility>
#include <list>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>

namespace Base
{
class XMLReader;
class Writer;
}

namespace Gui
{
class Document;
class MergeDocuments;
class ViewProviderDocumentObject;
}

namespace Spreadsheet
{
class Sheet;
}

namespace App
{
enum class AddObjectOption
{
    None = 0,
    SetNewStatus = 1,
    SetPartialStatus = 2,
    UnsetPartialStatus = 4,
    DoSetup = 8,
    ActivateObject = 16
};
using AddObjectOptions = Base::Flags<AddObjectOption>;

enum class DocumentSaveAsStatus
{
    Saved,
    DestinationExists,
    SaveFailed,
};

/** The authoritative relationship between the in-memory document and its canonical file. */
enum class DocumentFileState
{
    NotSaved,
    Clean,
    Modified,
};

/** Persistent change categories.  These deliberately exclude session-only view activity. */
enum class DocumentFileChange
{
    None = 0,
    Model = 1,
    Appearance = 2,
};
using DocumentFileChanges = Base::Flags<DocumentFileChange>;

/** Whether a persistent change belongs to the current App transaction. */
enum class DocumentFileChangeOwnership
{
    AutoTransaction,
    Sticky,
};

enum class DocumentSaveIntent
{
    Canonical,
    Force,
    SaveAs,
    Copy,
    Recovery,
};

enum class DocumentSaveDisposition
{
    Written,
    Unchanged,
    CopyWritten,
    Failed,
};

struct AppExport DocumentSaveOutcome
{
    DocumentSaveIntent intent {DocumentSaveIntent::Canonical};
    /// Canonical identity retained by the document after the request.
    std::string canonicalPath;
    /// Destination attempted or written by this request (copy/recovery included).
    std::string targetPath;
    DocumentSaveDisposition disposition {DocumentSaveDisposition::Failed};
    bool fileWritten {false};
    /// True only after the installed file passed the platform's strongest
    /// available durability verification. POSIX also fsyncs the parent
    /// directory; Windows flushes the installed file handle because Win32
    /// exposes no directory-fsync equivalent.
    bool durabilityVerified {false};
    DocumentFileState resultingState {DocumentFileState::NotSaved};
    DocumentFileChanges pendingChanges;
    bool lastCanonicalSaveFailed {false};
    std::string errorCode;
    std::string message;
    /// Non-fatal post-replacement or observer-maintenance diagnostics.
    std::vector<std::string> warnings;

    [[nodiscard]] bool succeeded() const noexcept
    {
        return disposition != DocumentSaveDisposition::Failed;
    }
};

struct AppExport DocumentMutationReadiness
{
    bool stableEventSupported {true};
    bool ready {false};
    bool pendingTransaction {false};
    int bookedTransaction {0};
    bool transactionLocked {false};
    bool recomputing {false};
    bool mustExecute {false};
    bool pendingRemoval {false};
    bool commitBarrier {false};
    bool notificationReplay {false};
    bool poisoned {false};
    bool quarantined {false};
    std::string diagnostic;
};

enum class RemoveObjectOption
{
    None = 0,
    MayRemoveWhileRecomputing = 1,
    MayDestroyOutOfTransaction = 2,
    DestroyOnRollback = 4,
    PreserveChildrenVisibility = 8
};
using RemoveObjectOptions = Base::Flags<RemoveObjectOption>;

}
ENABLE_BITMASK_OPERATORS(App::AddObjectOption)
ENABLE_BITMASK_OPERATORS(App::RemoveObjectOption)
ENABLE_BITMASK_OPERATORS(App::DocumentFileChange)

namespace App
{
class TransactionalObject;
class DocumentObject;
class DocumentObjectExecReturn;
class Document;
class DocumentPy;
class Application;
class Transaction;
class DocumentCommitCoordinator;
class DocumentCollaborationService;
class DocumentRecomputeCoordinator;
class DocumentExecutionLane;
class DocumentGraphWriteGuard;
class DocumentHandle;
class RecomputeHandle;
class StringHasher;
class DocumentRevisionIndex;
struct CollaborationAtomicPresentationWrite;
struct DocumentRevisionPublicationRequest;
struct DocumentIdentity;
struct DocumentRevisionIdentityBinding;
struct DocumentRecomputeSnapshot;
struct DocumentWriterGate;
struct CollaborationDeferredExternalRecompute;
struct RecoverySnapshotSaveOptions;
namespace Internal
{
class DocumentCollaborationConcurrencyTestAccess;
class DocumentStructuralCompatibilityTestAccess;
class CollaborationStructuralMutationRecorder;
class GenericIsolatedRecomputeAccess;
struct RecomputeBacklinkTarget;
struct RecomputeObjectAttachment;
class PreparedLabelReferenceUpdates;
class NestedCommitBookingTestAccess;
class DocumentExecutionLaneTestAccess;
class PropertyWriterSpan;
#if defined(FREECAD_DOCUMENTFILEWRITER_TEST_API)
class DocumentRecomputeTeardownTestAccess;
#endif
struct DocumentFileReplacementResult;
#if defined(FREECAD_DOCUMENTFILEWRITER_TEST_API)
enum class DocumentPostDurableSaveCheckpoint
{
    BeforeBackupMaintenance,
    BeforeProgramVersionUpdate,
    BeforeFailedReplacementRecoveryWarning,
    BeforeFailedReplacementOutcomePromotion,
};
using DocumentPostDurableSaveCheckpointHook =
    void (*)(DocumentPostDurableSaveCheckpoint);
AppExport void setDocumentPostDurableSaveCheckpointHookForTesting(
    DocumentPostDurableSaveCheckpointHook hook) noexcept;
using DocumentRecomputeTeardownListCaptureHook = void (*)(const Document&);
AppExport void setDocumentRecomputeTeardownListCaptureHookForTesting(
    DocumentRecomputeTeardownListCaptureHook hook) noexcept;
#endif
class AppExport CollaborationImportReplay
{
public:
    virtual ~CollaborationImportReplay() = default;
    [[nodiscard]] virtual Base::XMLReader& reader() noexcept = 0;
    virtual void restoreImportedModelFiles() = 0;
    virtual void restoreImportedFiles(
        const std::vector<DocumentObject*>& objects) = 0;
};
}
using StringHasherRef = Base::Reference<StringHasher>;

struct CollaborationRollbackResult
{
    bool restored {true};
    std::array<char, 1024> diagnostic {};
};

/**
 * Where a recompute plan's feature code runs.
 *
 * OwnerThread is the default because it is the only venue an interactive
 * session or a test suite can afford: the isolated venue spawns one
 * FreeCADCmd worker per feature, measured at 2170ms against 4ms in process
 * (see "Run ordinary recomputes on the owner thread"). Isolated is for a
 * caller that has explicitly traded latency for not running object code
 * inside its own commit -- it is the venue that refuses a feature whose
 * runtime type cannot be serialized instead of letting execute() reach into
 * the live document.
 *
 * Isolated is a request, not a guarantee. A target that does not opt into
 * worker execution still falls back to the owner thread, because refusing it
 * would leave Draft, Arch, FEM, PartDesign, Spreadsheet and every user macro
 * permanently touched and invalid.
 */
enum class RecomputeVenue : std::uint8_t
{
    OwnerThread,
    Isolated,
};

using DocumentRecomputeId = std::uint64_t;

/**
 * @brief A class that represents a FreeCAD document.
 *
 * A document is a container for all objects that are part of a FreeCAD
 * project.  Besides managing the objects, it also maintains properties itself.
 * As such, it is also a PropertyContainer.
 *
 * @ingroup DocumentGroup
 * @details For a more high-level discussion see the topic @ref DocumentGroup "Document".
 */
class AppExport Document: public PropertyContainer
{
    PROPERTY_HEADER_WITH_OVERRIDE(App::Document);

public:
    // clang-format off
    /// Defines the position of the status bits for documents.
    enum Status
    {
        /// Avoid recomputing the document.
        SkipRecompute = 0,
        /// Keep trailing digits in the object names when reading objects.
        KeepTrailingDigits = 1,
        /// Whether the document can be closed.
        Closable = 2,
        /// Whether the document is currently being restored.
        Restoring = 3,
        /// Whether the document is currently recomputing.
        Recomputing = 4,
        /** Whether the document is being partially restored,
         * typically meaning that there was an error.
         */
        PartialRestore = 5,
        /// Whether the document is currently importing objects.
        Importing = 6,
        /** Whether the document is a partial document,
         * meaning that it is not fully loaded.
         */
        PartialDoc = 7,
        /// Whether only the editing or active object is recomputed if SkipRecompute is set.
        AllowPartialRecompute = 8,
        /// Whether the document is a temporary document, meaning that it is not saved to a file.
        TempDoc = 9,
        /// Whether the document has an error during restore.
        RestoreError = 10,
        /// Whether any linked document's time stamp has changed during restore time.
        LinkStampChanged = 11,
        /// Whether errors are reported if the recompute failed.
        IgnoreErrorOnRecompute = 12,
        /// Whether a recompute is necessary on restore for migration purposes.
        RecomputeOnRestore = 13,
        /// Whether the local coordinate system of older versions should be migrated.
        MigrateLCS = 14,
        /** Whether the content being restored is a same-version state transfer.
         *
         * Set while a document is populated from an archive that this exact
         * program version wrote out of an already-restored in-memory document,
         * as the isolated recompute worker does.  Such content is by
         * construction current, so deprecated-property migrations must not run
         * against it: they are file-format upgrades, and re-applying one to
         * already-migrated state rewrites live values.  Guard every such
         * migration with DocumentObject::isRestoringDeprecatedSchema().
         */
        CurrentSchemaTransfer = 15,
        /// Whether the document was created without a view and has not been shown yet.
        HiddenDoc = 16
    };

    /** Suppress authoritative file-change tracking for temporary render/cache work. */
    class AppExport FileChangeTrackingScope final
    {
    public:
        explicit FileChangeTrackingScope(Document& document);
        ~FileChangeTrackingScope();

        FileChangeTrackingScope(const FileChangeTrackingScope&) = delete;
        FileChangeTrackingScope& operator=(const FileChangeTrackingScope&) = delete;

    private:
        Document& document;
        bool previous;
    };
    // clang-format on

    // NOLINTBEGIN
    /** @name Properties
     * @{
     */

    /// The long name of the document (utf-8 coded).
    PropertyString Label;

    /// The fully qualified (with path) file name (utf-8 coded).
    PropertyString FileName;

    /// The creator's name (utf-8).
    PropertyString CreatedBy;
    /// The date when the document was created.
    PropertyString CreationDate;
    /// The user that last modified the document.
    PropertyString LastModifiedBy;
    /// The date when the document was last modified.
    PropertyString LastModifiedDate;
    /// The company name (utf-8, optional).
    PropertyString Company;
    /// The Unit System for this document.
    PropertyEnumeration UnitSystem;
    /// A long comment or description (utf-8 with line breaks).
    PropertyString Comment;
    /// The Id, e.g. a Part number.
    PropertyString Id;
    /// A unique identifier of the document.
    PropertyUUID Uid;
    /// The full name of the licence e.g. "Creative Commons Attribution". See https://spdx.org/licenses/.
    PropertyString License;
    /// The URL to the license description or contract.
    PropertyString LicenseURL;
    /// Meta descriptions.
    PropertyMap Meta;
    /// Material descriptions, used and defined in the Material module.
    PropertyMap Material;
    /// Read-only name of the temp dir created when the document is opened.
    PropertyString TransientDir;
    /// Tip object of the document (if any).
    PropertyLink Tip;
    /// Tip object name of the document (if any).
    PropertyString TipName;
    /// Whether to show hidden items in TreeView.
    PropertyBool ShowHidden;
    /// Whether to use hasher on topological naming.
    PropertyBool UseHasher;
    /// @}

    /** @name Signals of the document
     * @{
     */
    // clang-format off
    // Document-scoped signals use MainThreadSignal so GUI observers can rely on
    // main-thread delivery even when recompute runs on a worker. Raw
    // DocumentObject signals intentionally keep their same-thread semantics.

    /// Signal before changing a document property.
    App::MainThreadSignal<void(const Document&, const Property&)> signalBeforeChange;
    /// Signal on a changed document property.
    App::MainThreadSignal<void(const Document&, const Property&)> signalChanged;
    /// Signal on new object.
    App::MainThreadSignal<void(const DocumentObject&)> signalNewObject;
    /// Signal on a deleted object.
    App::MainThreadSignal<void(const DocumentObject&)> signalDeletedObject;
    /// Signal before changing an object.
    App::MainThreadSignal<void(const DocumentObject&, const Property&)> signalBeforeChangeObject;
    /// Signal on a changed object.
    App::MainThreadSignal<void(const DocumentObject&, const Property&)> signalChangedObject;
    /// Signal on a manually called DocumentObject::touch().
    App::MainThreadSignal<void(const DocumentObject&)> signalTouchedObject;
    /// Signal on relabeled object.
    App::MainThreadSignal<void(const DocumentObject&)> signalRelabelObject;
    /// Signal on an activated object.
    App::MainThreadSignal<void(const DocumentObject&)> signalActivatedObject;
    /// Signal on a created object.
    App::MainThreadSignal<void(const DocumentObject&, Transaction*)> signalTransactionAppend;
    /// Signal on a removed object.
    App::MainThreadSignal<void(const DocumentObject&, Transaction*)> signalTransactionRemove;
    /// Signal on undo.
    App::MainThreadSignal<void(const Document&)> signalUndo;
    /// Signal on redo.
    App::MainThreadSignal<void(const Document&)> signalRedo;

    /**
     * @brief Signal on load/save document.
     *
     * This signal is given when the document gets streamed.  You can use this
     * hook to write additional information in the file (like Gui::Document
     * does).
     */
    App::MainThreadSignal<void(Base::Writer&)> signalSaveDocument;
    /// Signal on restoring a document.
    App::MainThreadSignal<void(Base::XMLReader&)> signalRestoreDocument;
    /// Signal on exporting objects.
    App::MainThreadSignal<void(const std::vector<DocumentObject*>&, Base::Writer&)> signalExportObjects;
    /// Signal on exporting view objects.
    App::MainThreadSignal<void(const std::vector<DocumentObject*>&, Base::Writer&)> signalExportViewObjects;
    /// Signal on importing objects.
    App::MainThreadSignal<void(const std::vector<DocumentObject*>&, Base::XMLReader&)> signalImportObjects;
    /// Signal on importing view objects.
    App::MainThreadSignal<void(const std::vector<DocumentObject*>&, Base::Reader&,
                                 const std::map<std::string, std::string>&)> signalImportViewObjects;
    /// Signal after finishing importing objects.
    App::MainThreadSignal<void(const std::vector<DocumentObject*>&)> signalFinishImportObjects;
    /// Signal starting a save action to a file.
    App::MainThreadSignal<void(const Document&, const std::string&)> signalStartSave;
    /// Signal finishing a save action to a file.
    App::MainThreadSignal<void(const Document&, const std::string&)> signalFinishSave;
    /// Signal when authoritative persistent file state or its failure overlay changes.
    App::ResilientMainThreadSignal<void(const Document&)>& signalFileChangeStateChanged();
    /// Signal exactly once for each completed structured save request.
    App::ResilientMainThreadSignal<void(const Document&, const DocumentSaveOutcome&)>&
        signalSaveOutcome();
    /// Signal before recomputing the document.
    App::MainThreadSignal<void(const Document&)> signalBeforeRecompute;
    /// Signal after recomputing the document but before the document is fully
    /// stable again. Observers that require a fully stable post-recompute
    /// state should wait for signalBecameStable().
    App::MainThreadSignal<void(const Document&, const std::vector<DocumentObject*>&)>
        signalRecomputed;
    /// Signal after recomputing an object.
    App::MainThreadSignal<void(const DocumentObject&)> signalRecomputedObject;
    /// Signal on a new opened transaction.
    App::MainThreadSignal<void(const Document&, std::string)> signalOpenTransaction;
    /// Signal on a committed transaction.
    App::MainThreadSignal<void(const Document&)> signalCommitTransaction;
    /// Signal on an aborted transaction.
    App::MainThreadSignal<void(const Document&)> signalAbortTransaction;
    /// Signal after document recompute/transaction state has fully unwound and
    /// observers may treat the document as stable again.
    App::ResilientMainThreadSignal<void(const Document&)> signalBecameStable;
    /// Signal on a skipping a recompute.
    App::MainThreadSignal<void(const Document&, const std::vector<DocumentObject*>&)> signalSkipRecompute;
    /// Signal on finishing restoring an object.
    App::MainThreadSignal<void(const DocumentObject&)> signalFinishRestoreObject;
    /// Signal on a changed property in the property editor.
    App::MainThreadSignal<void(const Document&, const Property&)> signalChangePropertyEditor;
    /// Signal on setting a value in an external link.
    App::MainThreadSignal<void(std::string)> signalLinkXsetValue;

    // clang-format on
    /// @}
    // NOLINTEND

    /// Clear the document of all its administration.
    void clearDocument();

    /** @name File handling of the document
     * @{
     */

    /// Save the document to the file in Property Path
    bool save();

    /// Save canonically and report whether bytes were written or the file was already current.
    DocumentSaveOutcome saveWithOutcome();

    /// Rewrite the canonical file even when no persistent change is pending.
    DocumentSaveOutcome forceSave();

    /**
     * @brief Save the document to a specified file.
     *
     * @param[in] file: The file name to save the document to.
     */
    bool saveAs(const char* file);

    /**
     * @brief Save the document to a specified file under a native overwrite policy.
     *
     * Existing destinations other than the document's current file are rejected
     * when @p overwrite is false.  The policy check and persistence decision stay
     * inside App so adapter code never becomes filesystem authority.
     */
    DocumentSaveAsStatus saveAsWithPolicy(const char* file, bool overwrite);

    /// Save As with staged identity and a structured, non-throwing outcome.
    DocumentSaveOutcome saveAsWithOutcome(const char* file, bool overwrite = false);

    /// Save As with a conflict-safe, recoverable destination SHA-256 CAS.
    ///
    /// The replacement path uses strict no-replace move-aside/verify/install
    /// primitives. It preserves displaced versions and recovery paths, but has
    /// a brief crash-guarded window in which the destination name is unavailable.
    /// Platforms without the required primitive fail before mutating the target.
    DocumentSaveOutcome saveAsWithOutcome(const char* file,
                                          bool overwrite,
                                          const std::string& expectedDestinationSha256);

    /**
     * @brief Save a copy of the document to a specified file.
     *
     * @param[in] file: The file name to save the copy to.
     */
    bool saveCopy(const char* file) const;

    /// Always write a copy without moving the canonical savepoint.
    DocumentSaveOutcome saveCopyWithOutcome(const char* file);

    /// Return true only when persistent content differs from its savepoint.
    [[nodiscard]] bool hasPendingFileChanges() const;

    /// Return the authoritative base file state.
    [[nodiscard]] DocumentFileState getFileChangeState() const;

    /// Opaque persistent-content tokens, for change detection across modal callbacks.
    /// These exclude canonical save/failure bookkeeping and never authorize a save.
    [[nodiscard]] std::array<std::uint64_t, 6> getPersistentFileChangeTokens() const;

    /// Return persistent change categories relative to the canonical savepoint.
    [[nodiscard]] DocumentFileChanges getPendingFileChanges() const;

    /// Return whether the last canonical save attempt failed.
    [[nodiscard]] bool lastCanonicalSaveFailed() const;

    /// Return no result while a save is in progress, an empty pair when unchanged,
    /// or the canonical file path and changed-content signature.
    [[nodiscard]] std::optional<std::pair<std::string, std::string>> externalFileChange(
        const std::string& guiPath) const;

    /// Return the intent of the serialization currently emitting legacy save signals.
    [[nodiscard]] DocumentSaveIntent getActiveSaveIntent() const noexcept;

    /**
     * Report a persistent change owned outside App (normally a ViewProvider appearance change).
     * Session-only, NoModify, transient, and nonpersistent changes must not call this method.
     */
    void markFileChange(DocumentFileChange category,
                        DocumentFileChangeOwnership ownership =
                            DocumentFileChangeOwnership::AutoTransaction);

    /// Compatibility bridge for legacy Gui::Document::setModified callers.
    void setCompatibilityFileModified(bool modified,
                                      DocumentFileChangeOwnership ownership =
                                          DocumentFileChangeOwnership::AutoTransaction);

    /// Publish a recovery-write outcome without moving the canonical savepoint.
    void reportRecoverySaveOutcome(const std::string& path,
                                   bool written,
                                   const std::string& message = {});

    /**
     * @brief Return whether App-side document state allows a recovery write.
     *
     * This intentionally does not account for GUI-only concerns such as an
     * active Gui transaction. Callers in Gui can combine this with their own
     * additional checks. App-side transaction scopes are tracked explicitly so
     * this does not depend on undo state being enabled.
     */
    bool canWriteRecoverySnapshot() const;

    /// Read-only mutation readiness used by GUI and automation health reporting.
    [[nodiscard]] DocumentMutationReadiness getMutationReadiness() const;

    /**
     * @brief Restore the document from the file in Property Path.
     *
     * @param[in] filename: The file name to restore the document from. If nullptr, then
     * use the file name in property 'FileName'.
     * @param[in] delaySignal: if true, the signals for restored objects are delayed until
     * all objects are restored.
     * @param[in] objNames: if not empty, only restore the objects with these
     * names.  This is useful to partially restore a document.  If empty,
     * restore all objects in the document.
     */
    void restore(const char* filename = nullptr,
                 bool delaySignal = false,
                 const std::vector<std::string>& objNames = {});

    /**
     * @brief Called after a document is restored.
     *
     * This function can be delayed in restore() if `delaySignal` is true.
     *
     * @param[in] checkPartial: Check if the document is partially loaded.
     *
     * @returns True if the document is restored.  Returning false means that
     * the document must have a full reload.
     */
    bool afterRestore(bool checkPartial = false);

    /**
     * @brief Called after a document is restored to check a list of objects.
     *
     * @param[in] checkPartial: Check if the document is partially loaded.
     * @param[in] objs: The list of objects to check.
     *
     * @returns True if the document is restored.  Returning false means that
     * the document must have a full reload.
     */
    bool afterRestore(const std::vector<DocumentObject*>& objs, bool checkPartial = false);

    /// The status of export.
    enum ExportStatus
    {
        NotExporting,
        Exporting,
    };

    /**
     * @brief Check if an object is being exported.
     * @param[in] obj: The object to check.
     * @return The export status.
     */
    ExportStatus isExporting(const DocumentObject* obj) const;

    /// Get the export info.
    ExportInfo exportInfo() const;

    /**
     * @brief Set the export info in this document.
     *
     * @param[in] info: The export info to set.
     */
    void setExportInfo(const ExportInfo& info);

    /**
     *@brief Export a list of objects to a stream.
     *
     * @param[in] objs: The list of objects to export.
     * @param[in, out] out: The output stream to write to.
     */
    void exportObjects(const std::vector<DocumentObject*>& objs, std::ostream& out);

    /**
     * Export an immutable object closure for the trusted isolated-recompute
     * worker. Unlike exportObjects(), this never adds diagnostic properties or
     * invokes extension export hooks, so capture cannot mutate the live model.
     */
    void exportObjectsForIsolatedRecompute(const std::vector<DocumentObject*>& objs,
                                           std::ostream& out);

    /**
     * @brief Write the dependency graph of this document.
     *
     * The output is in the DOT format of Graphviz.
     *
     * @param[in, out] out: The output stream to write to.
     */
    void exportGraphviz(std::ostream& out) const;

    /**
     * @brief Write the dependency graph of this document on the property
     * level.
     *
     * The Graphviz output represents dependencies between properties
     * (fine-grained recompute) instead of document objects.
     *
     * The output is in the DOT format of Graphviz.
     *
     * @param[in, out] out: The output stream to write to.
     */
    void exportGraphvizProp(std::ostream& out) const;

    /**
     * @brief Import objects from a stream.
     *
     * @param[in, out] reader: The XML reader to read from.
     * @return The list of imported objects.
     */
    std::vector<DocumentObject*> importObjects(Base::XMLReader& reader);

    /**
     * @brief Import any externally linked objects
     *
     * @param[in] objs: input list of objects. Only objects belonging to this document will
     * be checked for external links. And all found external linked object will be imported
     * to this document. Link type properties of those input objects will be automatically
     * reassigned to the imported objects. Note that the link properties of other objects
     * in the document but not included in the input list, will not be affected even if they
     * point to some object beining imported. To import all objects, simply pass in all objects
     * of this document.
     *
     * @return the list of imported objects
     */
    std::vector<DocumentObject*> importLinks(const std::vector<DocumentObject*>& objs = {});

    // Opens the document from its file name
    // void open (void);

    /// Check if the document has been saved.
    bool isSaved() const;

    /// Get the document name.
    const char* getName() const;

    /** Runtime identity and monotonic semantic revisions for collaboration. */
    DocumentIdentity collaborationIdentity() const;
    DocumentRevisionIndex& collaborationRevisions();
    const DocumentRevisionIndex& collaborationRevisions() const;
    DocumentCollaborationService& collaborationService();
    [[nodiscard]] bool collaborationCloseAdmissionActive() const noexcept;
    DocumentRecomputeCoordinator& recomputeCoordinator();
    const DocumentRecomputeCoordinator& recomputeCoordinator() const;
    bool collaborationRevisionPublicationSuppressed() const;
    bool collaborationRevisionPublicationSuppressed(const PropertyContainer* container) const;
    bool collaborationRevisionPublicationSuppressed(const Property* property) const;
    void beginCollaborationAtomicPresentationAudit(
        std::vector<CollaborationAtomicPresentationWrite> allowedWrites);
    void beginCollaborationReadOnlyPostconditionAudit();
    void noteCollaborationReadOnlyMutationAttempt() noexcept;
    void recordCollaborationAtomicPresentationEffects(
        const std::vector<DocumentRevisionPublicationRequest>& effects,
        const Property* property = nullptr) noexcept;
    [[nodiscard]] bool collaborationAtomicPresentationAuditViolated() const noexcept;
    void endCollaborationAtomicPresentationAudit() noexcept;
    std::string collaborationObjectIdentity(const DocumentObject& object) const;
    /** True only when aborting the active transaction removes this live object. */
    [[nodiscard]] bool collaborationTransactionOwnsNewObject(
        const DocumentObject& object) const noexcept;
    void publishCollaborationMutation(const PropertyContainer& container, bool structural);
    bool collaborationPreparationSupported() const;
    /** True while deferred collaboration ObjectChanged notifications replay. */
    [[nodiscard]] bool collaborationNotificationsReplaying() const noexcept;

    /// Dynamic-property schema is serialized independently from transient
    /// property values.  This predicate deliberately excludes only schemas
    /// marked Prop_NoPersist.
    static bool dynamicPropertySchemaAffectsPersistence(const Property* property) noexcept;

    Property* addDynamicProperty(std::string_view type,
                                 const char* name = nullptr,
                                 const char* group = nullptr,
                                 const char* doc = nullptr,
                                 short attr = 0,
                                 bool ro = false,
                                 bool hidden = false) override;
    bool changeDynamicProperty(const Property* property,
                               const char* group,
                               const char* doc) override;
    bool renameDynamicProperty(Property* property, const char* name) override;
    bool removeDynamicProperty(const char* name) override;

    /// Get program version the project file was created with.
    const char* getProgramVersion() const;

    /**
     * @brief Get the filename of the document.
     *
     * @return For a saved document, this will be the content stored in
     * property 'Filename'.  For an unsaved temporary file, this will be the
     * content of property 'TransientDir'.
     */
    const char* getFileName() const;

    /// Copy the effective filename while its storage is protected. The caller must retain the document.
    [[nodiscard]] std::string getFileNameSnapshot() const;
    /// @}

    void Save(Base::Writer& writer) const override;
    void Restore(Base::XMLReader& reader) override;

    unsigned int getMemSize() const override;

    /** @name Object handling
     * @{
     */

    /**
     * @brief Add an object of given type to the document.
     *
     * Add an object of given type with @p pObjectName that should be ASCII to
     * this document and set it active.  Unicode names are set through the
     * Label property.
     *
     * @param[in] sType       the type of created object
     * @param[in] pObjectName if `nullptr` generate a new unique name based on @p
     * sType, otherwise use this name.
     * @param[in] isNew if false don't call the DocumentObject::setupObject()
     * callback (default is true)
     * @param[in] viewType    override the object's view provider name
     * @param[in] isPartial   indicate if this object is meant to be partially loaded
     *
     * @return The newly added object, or nullptr if it was removed during notification.
     */
    DocumentObject* addObject(
        std::string_view sType,
        const char* pObjectName = nullptr,
        bool isNew = true,
        const char* viewType = nullptr,
        bool isPartial = false
    );

    /**
     * @brief Add an object of a given type to the document.
     *
     * Add an object of a given type with @p pObjectName that should be ASCII
     * to this document and set it active.  Unicode names are set through the
     * Label property.
     *
     * @tparam T The type of created object.
     * @param[in] pObjectName if `nullptr` generate a new unique name based on
     * @p T, otherwise use this name.
     * @param[in] isNew if `false` don't call the DocumentObject::setupObject()
     * callback (default * is true)
     * @param[in] viewType    override object's view provider name
     * @param[in] isPartial   indicate if this object is meant to be partially loaded
     *
     * @return The newly added object, or nullptr if it was removed during notification.
     */
    template<typename T>
    T* addObject(const char* pObjectName = nullptr,
                 bool isNew = true,
                 const char* viewType = nullptr,
                 bool isPartial = false);

    /**
     * @brief Add multiple objects of a given type to the document.
     *
     * Add multiple objects of a given type with @p objectNames that should be
     * ASCII to this document.  Unicode names are set through the Label
     * property.
     *
     * @param[in] sType       The type of created object
     * @param[in] objectNames A list of object names
     * @param[in] isNew If false don't call the DocumentObject::setupObject()
     * callback (default is true)
     * @return One entry per name, with nullptr for objects removed by observers.
     */
    std::vector<DocumentObject*>
    addObjects(const char* sType, const std::vector<std::string>& objectNames, bool isNew = true);

    /**
     * @brief Remove an object from the document.
     *
     * @param[in] object The object to remove.
     */
    void removeObject(const DocumentObject* object);

    /**
     * @brief Remove an object from the document.
     *
     * @param[in] sName The name of the object to remove.
     */
    void removeObject(const char* sName);

    /**
     * @brief Add an existing object to the document.
     *
     * Add an existing feature with @p pObjectName (ASCII) to this document and set it active.
     * Unicode names are set through the Label property.
     *
     * This is an overloaded function of the function above and can be used to
     * create a feature outside and add it to the document afterwards.
     *
     * @param[in] obj The object to add.
     * @param[in] name if `nullptr` generate a new unique name based on @p
     * this name.
     *
     * @return false if an observer removed the object during notification.
     * @throws Base::RuntimeError If the object is already in the document.
     */
    bool addObject(DocumentObject* obj, const char* name = nullptr);

    /**
     * @brief Check whether the document contains a document object.
     *
     * @note Testing the @c DocumentObject's @c pDoc pointer is not sufficient
     * because removeObject() leaves @c _pDoc unchanged.
     *
     * @param[in] pcObject The object to check.
     *
     * @return Returns true if the object is in this document, false otherwise.
     */
    bool containsObject(const DocumentObject* pcObject) const;

    /**
     * @brief Copy objects from another document to this document.
     *
     * @param[in] objs The objects to copy.
     * @param[in] recursive if true, then all objects this object depends on are
     * copied as well. By default @a recursive is false.
     *
     * @param[in] returnAll: if true, return all copied objects including those
     * auto included by recursive searching. If false, then only return the
     * copied object corresponding to the input objects.
     *
     * @return Returns the list of objects copied.
     */
    std::vector<DocumentObject*> copyObject(const std::vector<DocumentObject*>& objs,
                                            bool recursive = false,
                                            bool returnAll = false);

    /**
     * @brief Move an object from another document to this document.
     *
     * @param[in] obj The object to move.
     * @param[in] recursive If true then all objects this object depends on
     * are moved as well.  By default @a recursive is false.
     *
     * @returns The moved object itself or `nullptr` if the object is already part of this
     * document.
     */
    DocumentObject* moveObject(DocumentObject* obj, bool recursive = false);

    /// Get the active Object of this document.
    DocumentObject* getActiveObject() const;

    /**
     * @brief Get the object with the given name.
     *
     * @param[in] Name The name of the object to get.
     *
     * @return The document object with the given name or `nullptr` if no such
     * object exists.
     */
    DocumentObject* getObject(const char* Name) const;

    /**
     * @brief Get the object with the given id.
     *
     * @param[in] id The id of the object to get.
     * @return The document object with the given id or `nullptr` if no such
     * object exists.
     */
    DocumentObject* getObjectByID(long id) const;

    /**
     * @brief Check whether the object is in this document.
     *
     * @param[in] pFeat The object to check.
     * @return Returns true if the object is in this document, false otherwise.
     */
    bool isIn(const DocumentObject* pFeat) const;

    /**
     * @brief Get the name of an object.
     *
     * @param[in] pFeat The object to get the name of.
     *
     * @return The name of the object or `nullptr` if the object is not in this document.
     */
    const char* getObjectName(const DocumentObject* pFeat) const;

    /**
     * @brief Get a unique name for an object given a proposed name.
     *
     * @param[in] proposedName The proposed name for the object.
     *
     * @return A unique name for the object or an empty string if the proposed
     * name is empty.
     */
    std::string getUniqueObjectName(std::string_view proposedName) const;

    /**
     * @brief Get a unique label for an object.
     *
     * The name is different from any of the labels of any object in this
     * document, based on the given modelname.
     *
     * @param[in] modelName The base name to use for generating the label.
     * @param[in] digitCount The number of digits to use for the numeric suffix.
     *
     * @return A unique label for the object.
     */
    std::string getStandardObjectLabel(const char* modelName, int digitCount) const;

    /**
     * @brief Check if an object name and a label have the same base.
     *
     * Determine if a given DocumentObject Name and a proposed Label are based
     * on the same base name.
     *
     * @param[in] name The object name.
     * @param[in] label The proposed label.
     *
     * @return Returns true if the base names are the same, false otherwise.
     */
    bool haveSameBaseName(std::string_view name, std::string_view label);

    /// Get a list of the document's objects including the dependencies.
    std::vector<DocumentObject*> getDependingObjects() const;

    /// Get a list of all document objects.
    const std::vector<DocumentObject*>& getObjects() const;

    /**
     * @brief Get all objects of a given type.
     *
     * @param[in] typeId The type to search for.
     * @return A vector of objects of the given type.
     */
    std::vector<DocumentObject*> getObjectsOfType(const Base::Type& typeId) const;

    /**
     * @brief Get all objects of any of the given types.
     *
     * @param[in] types The types to search for.
     * @return A vector of objects of any of the given types.
     */
    std::vector<DocumentObject*> getObjectsOfType(const std::vector<Base::Type>& types) const;

    /**
     * @brief Get all objects with a given extension.
     *
     * @param[in] typeId The extension type to search for.
     * @param[in] derived If true, also include objects with extensions
     * derived from the given one.
     *
     * @return A vector of objects with the given extension.
     */
    std::vector<DocumentObject*> getObjectsWithExtension(const Base::Type& typeId,
                                                         bool derived = true) const;

    /**
     * @brief Find objects by type, name, and label.
     *
     * Find the objects that match all criteria.  It is possible to ignore the
     * name or label.
     *
     * @param[in] typeId The type to search for.
     * @param[in] objname The name of the object to search for, or `nullptr` to
     * ignore searching for the name.
     * @param[in] label The label of the object to search for, or `nullptr` to
     * ignore searching for the label.
     *
     *@return A vector of objects matching the given criteria.
     */
    std::vector<DocumentObject*>
    findObjects(const Base::Type& typeId, const char* objname, const char* label) const;

    /**
     * @brief Get all objects of a given type.
     *
     * @tparam T The type to search for.
     * @return A vector of objects of the given type.
     */
    template<typename T>
    inline std::vector<T*> getObjectsOfType() const;

    /**
     * @brief Count the number of objects of a given type.
     *
     * @tparam T The type to search for.
     * @return The number of objects of the given type.
     */
    template<typename T>
    inline int countObjectsOfType() const;

    /**
     * @brief Count the number of objects of a given type.
     *
     * @param[in] typeName The name of the type to search for.
     * @return The number of objects of the given type.
     */
    int countObjectsOfType(const char* typeName) const;

    /// Get the number of objects in the document
    int countObjects() const;
    /// @}

    /** @name Methods for modification and state handling.
     * @{
     */

    /**
     * @brief Remove all modifications.
     *
     * After this call The document becomes Valid again.
     */
    void purgeTouched();

    /** Set the caller's open transaction aside so a collaboration commit can
     * own its own, and report whether one was parked. The commit's transaction
     * is folded back into it when it finalizes. */
    bool parkTransactionForNestedCommit();

    /** Restore a parked transaction after a nested commit that did not fold
     * into it, i.e. one that rolled back.
     *
     * Called from ~ParkedTransactionGuard(), so it must not throw: a throw
     * unwinding into another throw during that unwind would terminate. */
    void restoreParkedTransactionAfterNestedCommit() noexcept;

    /** Whether a caller's transaction is currently parked. */
    [[nodiscard]] bool hasParkedNestedTransaction() const noexcept;

    /** Drop every deferred notification that names an object being destroyed.
     *
     * Replaying one would reach through the freed object. Called from
     * ~DocumentObject() while a commit barrier is open. */
    void discardCollaborationNotificationsForDestroyedObject(
        const DocumentObject* object) noexcept;

    /** Repoint or drop every deferred notification naming a transaction that
     * is going away.
     *
     * A deferred TransactionAppend/Remove holds a raw Transaction*, and a
     * recompute commit discards its own transaction (or folds it into the
     * caller's), so replaying one afterwards would reach through freed memory.
     * With a replacement the records moved there and the notification follows
     * them. Without one the transaction is simply gone: an append has nothing
     * left to append to and is dropped, while a remove keeps its contract by
     * reporting a null transaction, which is how Gui::Document is told that
     * no undo will restore the view provider. */
    void retargetCollaborationTransactionNotifications(
        const Transaction* retiring,
        Transaction* replacement) noexcept;

    /**
     * @brief Settle one feature the recompute has just finished with.
     *
     * Clears the feature's touch state and marks the objects that depend on
     * it for recompute, so a partial recompute still leaves the rest of the
     * graph knowing it is stale.
     */
    void settleRecomputedFeature(DocumentObject& object);

    /// Check if there is any touched object in this document.
    bool isTouched() const;

    /// Check if there is any object must execute in this document.
    bool mustExecute() const;

    /// Get all touched objects.
    std::vector<DocumentObject*> getTouched() const;

    /**
     * @brief Set the document to be closable.
     *
     * This is on by default.
     */
    void setClosable(bool c);

    /// Check whether the document can be closed.
    bool isClosable() const;

    /// True while a CloseExclusionScope is alive. Safe to call from any thread.
    bool isCloseExcluded() const noexcept;

    /**
     * Lock-free RAII pin keeping this document alive while a property setter or
     * one of its inline property notifications is executing.  A reentrant close
     * from a Python observer must be refused instead of destroying the document
     * under the native frame that is still using it.
     */
    class AppExport PropertyMutationFrameGuard
    {
    public:
        explicit PropertyMutationFrameGuard(Document* document) noexcept;
        explicit PropertyMutationFrameGuard(Document& document) noexcept;
        ~PropertyMutationFrameGuard() noexcept;

        PropertyMutationFrameGuard(const PropertyMutationFrameGuard&) = delete;
        PropertyMutationFrameGuard& operator=(const PropertyMutationFrameGuard&) = delete;
        PropertyMutationFrameGuard(PropertyMutationFrameGuard&&) = delete;
        PropertyMutationFrameGuard& operator=(PropertyMutationFrameGuard&&) = delete;
        static void* operator new(std::size_t) = delete;
        static void* operator new[](std::size_t) = delete;

    private:
        Document* _document {nullptr};
        std::shared_ptr<std::atomic<std::size_t>> _depth;
        PropertyMutationFrameGuard* _previous {nullptr};
        friend class Document;
    };

    /// True while any thread holds a PropertyMutationFrameGuard on this document.
    [[nodiscard]] bool propertyMutationFrameActive() const noexcept;
    /// True while the current thread holds a PropertyMutationFrameGuard on this document.
    [[nodiscard]] bool propertyMutationFrameActiveOnCurrentThread() const noexcept;

    /// Set the document to autoCreated, this is off by default.
    void setAutoCreated(bool);

    /// Check whether the document is autoCreated.
    bool isAutoCreated() const;
    /// check whether the document is read-only (loaded from a read-only file)
    bool isReadOnlyFile() const;
    /**
     * @brief Recompute touched features.
     *
     * @param[in] objs The subset of objects to recompute. If empty, then all
     * object in this document are checked to be recomputed.
     *
     * @param[in] force If true, force a recompute even if the document is
     * marked to skip recomputes.
     * @param[out] hasError If not `nullptr`, set to true if there was any error.
     * @param[in] options A bitmask of DependencyOption.
     *
     * @returns The number of objects recomputed.
     */
    int recompute(const std::vector<DocumentObject*>& objs = {},
                  bool force = false,
                  bool* hasError = nullptr,
                  int options = 0);

    /** Submit the same detached recompute used by recompute() and return immediately. */
    [[nodiscard]] std::unique_ptr<RecomputeHandle> recomputeAsync(
        const std::vector<DocumentObject*>& objs = {},
        bool force = false,
        int options = 0,
        RecomputeVenue venue = RecomputeVenue::OwnerThread,
        DocumentRecomputeId admissionId = 0,
        std::vector<DocumentRevisionObservation> expectedRevisions = {});

    /** Thread-safe GUI-facing document reference for non-blocking command admission. */
    [[nodiscard]] DocumentHandle executionHandle() const;

    [[nodiscard]] DocumentExecutionLane* executionLane() noexcept;
    [[nodiscard]] const DocumentExecutionLane* executionLane() const noexcept;

    /** True on the thread that owns serial model execution for this document. */
    [[nodiscard]] bool isCollaborationOwnerThread() const noexcept;

    /** Bind the per-document execution lane after collaboration identity registration. */
    void startExecutionLane(DocumentRevisionIdentityBinding identity);

    /** Request cooperative lane shutdown before document destruction. */
    void shutdownExecutionLane();

    /**
     * @brief Recompute a single object.
     *
     * @param[in] Feat The object to recompute.
     * @param[in] recursive If true, then all objects depending on this object
     * are recomputed as well.
     *
     * @return True if the object was recomputed, false if there was an error.
     */
    bool recomputeFeature(DocumentObject* Feat, bool recursive = false);

    /**
     * @brief Get the text of the error for a specified object.
     * @param[in] Obj The object to get the error text for.
     *
     * @return The error text, or `nullptr` if there is no error.
     */
    const char* getErrorDescription(const DocumentObject* Obj) const;

    /**
     * @brief Get the status of this document for a given status bit.
     *
     * @param[in] pos The status bit to check.
     * @return The status of the given bit.
     */
    bool testStatus(Status pos) const;

    /**
     * @brief Set or unset a status bit of this document.
     *
     * @param[in] pos The status bit to set or unset.
     * @param[in] on If true, set the bit, if false, unset the bit.
     */
    void setStatus(Status pos, bool on);
    /// @}


    /** @name Methods for the Undo, Redo, and Transaction handling.
     *
     * The concept of a transaction ID ensures that each transaction is unique
     * inside the document. Multiple transactions from different documents can
     * be grouped together with the same transaction ID.
     *
     * When undoing, a Gui component can query getAvailableUndo(id) to see if
     * it is possible to undo with a given ID.  If there are more than one undo
     * transactions, this means that there are other transactions before the
     * given ID. The Gui component shall ask the user if they want to undo
     * multiple steps.  And if the user agrees, calling undo(id) unrolls all
     * transactions before and including the one with the given ID. The same
     * applies for redo.
     *
     * The transaction ID described here is fully backward compatible.  Calling
     * the APIs with a default id=0 gives the original behavior.
     *
     * @{
     */

    /// Set the transaction mode.
    void setTransactionMode(int iMode);

    /**
     * @brief Open a new command Undo/Redo.
     *
     * A UTF-8 name can be specified.
     *
     * @param[in] name The transaction name.
     *
     * This function calls Application::setActiveTransaction(name) instead of
     * setup a potential transaction that will only be created if there are
     * actual changes.
     */
    int openTransaction(TransactionName name, int tid = 0);
    int openTransaction(std::string name, int tid = 0);

    // If the tid != 0, it will take the transaction id if it exists
    int setActiveTransaction(TransactionName name, int tid = 0);

    void lockTransaction();
    void unlockTransaction();
    bool isTransactionLocked() const;

    bool transacting() const;

    int getBookedTransactionID() const;

    /**
     * @brief Rename the current transaction.
     *
     * Rename the current transaction if it matches the given ID.
     *
     * @param[in] name The new name of the transaction.
     * @param[in] id The transaction ID to match.
     */
    void renameTransaction(const std::string& name, int id) const;

    /**
     * @brief Commit the Command transaction.
     *
     * Do nothing If there is no Command transaction open.
     */
    void commitTransaction();

    /// Abort the currently running transaction.
    void abortTransaction() const;

    /// Record a property in the open transaction. A booked id is opened first.
    /// No change signal is emitted.
    void captureActiveTransactionProperty(const TransactionalObject* who, const Property* what);
    /// Snapshot a live property into the inverse undo/redo transaction before it is applied.
    void captureInverseTransactionProperty(const TransactionalObject* who,
                                          const Property* what,
                                          bool restoreSerializedStatus);

    /// Check whether a transaction is open.
    bool hasPendingTransaction() const;

    /**
     * @brief Get the undo or redo transaction ID.
     *
     * Get the transaction ID starting from the back.
     *
     * @param[in] undo If true, get the undo transaction ID, if false get the
     * redo transaction ID.
     * @param[in] pos The position from the back, 0 is the last transaction,
     * 1 is the one before last, and so on.
     *
     * @return The transaction ID, or 0 if @p pos is out of range.
     */
    int getTransactionID(bool undo, unsigned pos = 0) const;

    /**
     * @brief Check if a transaction is open and its list is empty.
     *
     * @return True if there is a transaction open and its list is empty, true
     * if there is no open transaction, false if a transaction is open but its
     * list is not empty.
     */
    bool isTransactionEmpty() const;

    /**
     * @brief Set the undo limit.
     * @param[in] UndoMemSize The maximum memory in bytes.
     */
    void setUndoLimit(unsigned int UndoMemSize = 0);

    /**
     * @brief Get the undo memory size.
     * @return The memory used by the undo stack in bytes.
     */
    unsigned int getUndoMemSize() const;

    /**
     * @brief Set the Undo limit as stack size.
     *
     * @param[in] UndoMaxStackSize The maximum number of undos to store.
     */
    void setMaxUndoStackSize(unsigned int UndoMaxStackSize = 20);  // NOLINT
                                                                   //
    /// Get the maximum number of undos that can be stored.
    unsigned int getMaxUndoStackSize() const;

    /// Remove all stored undos and redos.
    void clearUndos();

    /**
     * @brief Get the number of undos stored.
     *
     * Get the number of stored for a given transaction ID. If @p id is 0, then
     * return the total number of undos stored.  If the number returned is greater
     * than 0, then this means that an undo will be effective.
     *
     * @param[in] id The transaction ID to match or 0 to get the total number of undos.
     *
     * @return The number of undos stored.
     */
    int getAvailableUndos(int id = 0) const;

    /// Get a list of the undo names.
    std::vector<std::string> getAvailableUndoNames() const;

    /// True when an undo entry snapshots \a propertyName on \a object.
    bool undoStackRecordsProperty(const TransactionalObject* object,
                                  const char* propertyName) const;

    /**
     * @brief Undo one or multiple steps.
     *
     * If @p id is 0, then undo one step.  If @p id is not 0, then undo
     * multiple steps until the transaction with the given ID is undone.
     *
     * @param[in] id The transaction ID to match or 0 to undo one step.
     *
     * @return Returns true if an undo was done, false if no undo was done.
     */
    bool undo(int id = 0);

    /**
     * @brief Get the number of redos stored.
     *
     * Get the number of stored redos for a given transaction ID. If @p id is 0,
     * then return the total number of redos stored.  If the number returned is
     * greater than 0, then this means that a redo will be effective.
     *
     * @param[in] id The transaction ID to match or 0 to get the total number of redos.
     *
     * @return The number of redos stored.
     */
    int getAvailableRedos(int id = 0) const;

    /// Get a list of the redo names.
    std::vector<std::string> getAvailableRedoNames() const;

    /**
     * @brief Redo one or multiple steps.
     *
     * If @p id is 0, then redo one step.  If @p id is not 0, then redo
     * multiple steps until the transaction with the given ID is redone.
     *
     * @param[in] id The transaction ID to match or 0 to redo one step.
     *
     * @return Returns true if a redo was done, false if no redo was done.
     */
    bool redo(int id = 0);

    /**
     * @brief Check if the document is performing a transaction.
     *
     * This function returns true if the document is in a transaction phase,
     * i.e. currently performing a redo/undo or rollback.
     *
     * @return True if the document is performing a transaction, false otherwise.
     */
    bool isPerformingTransaction() const;

    /**
     * @brief Register that a property of an object has changed in a transaction.
     *
     * @param[in] obj The object whose property has changed.
     * @param[in] prop The property that has changed.
     * @param[in] add If true, the property was added, if false it was removed.
     *
     * @warning This function is only for internal use.
     */
    void addOrRemovePropertyOfObject(TransactionalObject* obj, const Property* prop, bool add);

    /**
     * @brief Register that a property of an object has been renamed in a transaction.
     *
     * @param[in] obj The object whose property has changed.
     * @param[in] prop The property that has changed.
     * @param[in] newName The new name of the property.
     *
     * @warning This function is only for internal use.
     */
    void renamePropertyOfObject(TransactionalObject* obj, const Property* prop, const char* newName);

    /**
     * @brief Register in a transaction that a property move has been arranged.
     *
     * @param[in] obj The object whose property is moved.
     * @param[in] toBeMovedProp The property that is moved.
     * @param[in] target The object to which the property is moved.
     * @param[in] newProp The new property in the target object.
     */
    void arrangeMovePropertyOfObject(TransactionalObject* obj, const Property* toBeMovedProp,
                                     TransactionalObject* target, Property* newProp);
    /// @}

    /** @name Dependency items.
     * @{
     */

    /**
     * @brief Write the dependency graph of this document.
     *
     * The dependency graph is in Graphviz DOT format.
     *
     * @param[in, out] out The output stream to write to.
     */
    void writeDependencyGraphViz(std::ostream& out);

    /// Checks if the dependency graph is directed and has no cycles.
    static bool checkOnCycle();

    /**
     * @brief Get the Inlist of an object.
     *
     * The Inlist represents the list of objects that have an edge pointing to
     * @p me.  This means that these objects depend on @p me and that on a
     * recompute, @p me should be computed first.
     *
     * @param[in] me The object to get the Inlist for.
     *
     * @return The Inlist of the object.
     */
    std::vector<DocumentObject*> getInList(const DocumentObject* me) const;

    /// The position of option flags used by getDependencyList()
    enum DependencyOption
    {
        DepSort = 1,       ///< For a topologically sorted list
        DepNoXLinked = 2,  ///< Ignore external links
        DepNoCycle = 4,    ///< Ignore cyclic links
    };

    /**
     * @brief Get a list of all objects that the given objects depend on.
     *
     * This function is defined as static because it accepts objects from
     * different documents, and the returned list will contain dependent
     * objects from all relevant documents.
     *
     * @param[in] objs Objects for which we want to find the dependencies.
     * @param[in] options A bitmask of DependencyOption.
     *
     * @return A list of all objects that the given objects depend on.
     */
    static std::vector<DocumentObject*>
    getDependencyList(const std::vector<DocumentObject*>& objs, int options = 0);

    /**
     * @brief Get a list of documents that depend on this document.
     *
     * @param[in] sort If true, the returned list is topologically sorted.
     *
     * @return A list of documents that depend on this document.
     */
    std::vector<Document*> getDependentDocuments(bool sort = true);

    /**
     * @brief Get a list of documents that depend on the given documents.
     *
     * @param[in] docs The documents for which we want to find the dependencies.
     * @param[in] sort If true, the returned list is topologically sorted.
     *
     * @return A list of documents that depend on the given documents.
     */
    static std::vector<Document*> getDependentDocuments(std::vector<Document*> docs,
                                                        bool sort);

    // set Changed
    // void setChanged(DocumentObject* change);

    /**
     * @brief Get a list of topologically sorted objects.
     *
     * For more information on topological sorting see
     * https://en.wikipedia.org/wiki/Topological_sorting.
     *
     * @return A list of the topologically sorted objects of this document.
     */
    std::vector<DocumentObject*> topologicalSort() const;

    /**
     * @brief Get all root objects in the document.
     *
     * Root objects are objects that no other objects references.
     *
     * @return A list of all root objects.
     */
    std::vector<DocumentObject*> getRootObjects() const;

    /**
     * @brief Get all tree root objects in the document.
     *
     * These are objects that are at the root of the object tree.
     *
     * @return A list of all tree root objects.
     */
    std::vector<DocumentObject*> getRootObjectsIgnoreLinks() const;

    /**
     * @brief Get all possible paths from one object to another.
     *
     * This functions follows the outlist to find all paths from @p from to @p to.
     *
     * @param[in] from The object to start from.
     * @param[in] to The object to end at.
     *
     * @return A vector of object lists, each list is one path from @p from to
     * @p to.
     */
    std::vector<std::list<DocumentObject*>>
    getPathsByOutList(const DocumentObject* from, const DocumentObject* to) const;
    /// @}

    /**
     * @brief Add a string hasher to the document.
     *
     * This function is called by a property during save to store its
     * StringHasher. The StringHasher object is designed to be shared among
     * multiple objects.  We must not save duplicate copies of the same hasher,
     * and must be able to restore with the same sharing relationship. This
     * function returns whether the hasher has been added before by other
     * objects, and the index of the hasher. If the hasher has not been added
     * before, the object must save the hasher by calling StringHasher::Save
     *
     * @param[in] hasher The input hasher.
     *
     * @return Returns a pair<bool,int>. The boolean indicates if the
     * StringHasher has been added before. The integer is the hasher index.
     */
    std::pair<bool, int> addStringHasher(const StringHasherRef& hasher) const;

    /**
     * @brief Get a string hasher from the document given an index.
     *
     * This function is called by a property to restore its StringHasher.  The
     * caller is responsible for restoring the hasher if the caller is the
     * first owner of the hasher, i.e. if addStringHasher() returns true during
     * save.
     *
     * @param[in] index The index previously returned by calling
     * addStringHasher() during save. Or if the index is negative, return the
     * document's own string hasher.
     *
     * @return Return the resulting string hasher or a new one if the index is
     * not found.
     */
    StringHasherRef getStringHasher(int index = -1) const;

    /**
     * @brief Get the links to a given object.
     *
     * Get the links to an object that is contained in this document.  If the
     * object is `nullptr`, then all links in this document are returned.
     *
     * @param[in, out] links Holds the links found
     * @param[in] obj The linked object. If `nullptr`, then all links are returned.
     * @param[in] options: A bitmask of type GetLinkOption
     * @param[in] maxCount: limit the number of links returned, 0 means no limit
     * @param[in] objs: optional objects to search for, if empty, then all objects
     * of this document are searched.
     */
    void getLinksTo(std::set<DocumentObject*>& links,
                    const DocumentObject* obj,
                    int options,
                    int maxCount = 0,
                    const std::vector<DocumentObject*>& objs = {}) const;

    /**
     * @brief Check if there is any link to the given object.
     *
     * @param[in] obj The linked object.
     *
     * @return True if there is at least one link to the given object, false otherwise.
     */
    bool hasLinksTo(const DocumentObject* obj) const;

    /**
     * @brief Mark an object for recompute during restore.
     *
     * Called by objects during restore to ask for recompute.
     *
     * @param[in] obj The object to mark for recompute.
     */
    void addRecomputeObject(DocumentObject* obj);

    /// Get the old label of an object before it was changed.
    const std::string& getOldLabel() const
    {
        return oldLabel;
    }

    /**
     * @brief Rename object identifiers.
     *
     * @param[in] paths A map of old to new object identifiers.
     * @param[in] selector A function that returns true for objects that should
     * be renamed, and false for objects that should be skipped.  By default
     * all objects are renamed.
     */
    void renameObjectIdentifiers(
        const std::map<ObjectIdentifier, ObjectIdentifier>& paths,
        const std::function<bool(const DocumentObject*)>& selector =
            [](const DocumentObject*) {
                return true;
            });

    PyObject* getPyObject() override;

    std::string getFullName() const override;

    /// Check if there is any document restoring/importing.
    static bool isAnyRestoring();

    /// Register a new label.
    void registerLabel(std::string_view newLabel);
    /// Unregister a label.
    void unregisterLabel(std::string_view oldLabel);
    /// Check if a label exists.
    bool containsLabel(std::string_view label);
    /// Create a unique label based on the given modelLabel.
    std::string makeUniqueLabel(std::string_view modelLabel);

    friend class Application;
    friend AppExport bool writeRecoverySnapshotToTransientDir(
        const Document& document,
        const RecoverySnapshotSaveOptions& options);
    // because of transaction handling
    friend class TransactionalObject;
    friend class DocumentObject;
    friend class ObjectIdentifier;
    friend class DynamicProperty;
    friend class DocumentPy;
    friend class Property;
    friend class PropertyString;
    friend class Transaction;
    friend class TransactionDocumentObject;
    friend class MergeDocuments;
    friend class Internal::PreparedLabelReferenceUpdates;
    friend class DocumentCommitCoordinator;
    friend class DocumentCollaborationService;
    friend class DocumentExecutionLane;
    friend class DocumentGraphWriteGuard;
    friend class RecomputeHandle;
    friend class Gui::Document;
    friend class Gui::MergeDocuments;
    friend class Gui::ViewProviderDocumentObject;
    friend class Internal::DocumentCollaborationConcurrencyTestAccess;
    friend class Internal::DocumentStructuralCompatibilityTestAccess;
    friend class Internal::CollaborationStructuralMutationRecorder;
    friend class Internal::GenericIsolatedRecomputeAccess;
    friend class Internal::NestedCommitBookingTestAccess;
    friend class Internal::DocumentExecutionLaneTestAccess;
    friend class Internal::PropertyWriterSpan;
#if defined(FREECAD_DOCUMENTFILEWRITER_TEST_API)
    friend class Internal::DocumentRecomputeTeardownTestAccess;
#endif
    friend class ::Spreadsheet::Sheet;

    /// Refuses document close until destroyed, without locking undo transactions.
    /// The depth is atomic: the owner thread can enter or leave it while the
    /// GUI thread consults close admission.
    class AppExport CloseExclusionScope
    {
    public:
        explicit CloseExclusionScope(Document& document);
        ~CloseExclusionScope();

        CloseExclusionScope(const CloseExclusionScope&) = delete;
        CloseExclusionScope& operator=(const CloseExclusionScope&) = delete;

    private:
        Document& _document;
    };

    ~Document() override;

protected:
    /**
     * @brief Construct a new Document object.
     *
     * @param[in] documentName The name of the document.  The default value is
     * the empty string.
     * @param[in] documentLabel The initial label, installed before the document
     * is published to observers.  The default value is "Unnamed".
     */
    explicit Document(const char* documentName = "", const char* documentLabel = "Unnamed");

    /**
     *@brief Remove an object from the document.
     *
     * @param[in] pcObject The object to remove.
     * @param[in] options A bitmask of RemoveObjectOptions.
     */
    void _removeObject(DocumentObject* pcObject,
                       RemoveObjectOptions options = RemoveObjectOption::DestroyOnRollback
                           | RemoveObjectOption::PreserveChildrenVisibility);

    /**
     * @brief Add an object to the document.
     *
     * @param[in] pcObject The object to add.
     * @param[in] pObjectName if `nullptr` generate a new unique name based on @p
     * pcObject type, otherwise use this name.
     * @param[in] options A bitmask of AddObjectOptions.
     * @param[in] viewType Override object's view provider name.
     */
    bool _addObject(DocumentObject* pcObject, const char* pObjectName, AddObjectOptions options = AddObjectOption::ActivateObject, const char* viewType = nullptr);

    /**
     * @brief Check if a valid transaction is open.
     *
     * Check if a valid transaction is open, and if not, open a new
     * transaction.  With the arguments we can check what kind of transaction
     * we expect to be open.
     *
     * @param[in] pcDelObj The object being deleted, or `nullptr` if no
     * object is being deleted.
     * @param[in] What The property being changed, or `nullptr` if no property
     * is being changed.
     * @param[in] line The line number where this function is called.
     */
    void _checkTransaction(DocumentObject* pcDelObj, const Property* What, int line);

    /**
     * @brief Break dependencies of an object.
     *
     * Break all dependencies of an object, i.e. remove all links to and from
     * the object.
     *
     * @param[in] pcObject The object to break dependencies for.
     * @param[in] clear If true, then also clear all link properties of @p pcObject.
     */
    void breakDependency(DocumentObject* pcObject, bool clear);

    /**
     * @brief Read objects from an XML reader.
     *
     * @param[in, out] reader The XML reader to read from.
     * @return A vector of objects read.
     */
    std::vector<DocumentObject*> readObjects(Base::XMLReader& reader);

    /**
     * @brief Write objects to an XML writer.
     *
     * @param[in] objs The objects to write.
     * @param[in, out] writer The XML writer to write to.
     */
    void writeObjects(const std::vector<DocumentObject*>& objs, Base::Writer& writer) const;

    void writeObjectDeps(const std::vector<DocumentObject*>& objs, Base::Writer& writer) const;
    void writeObjectType(const std::vector<DocumentObject*>& objs, Base::Writer& writer) const;
    void writeObjectData(const std::vector<DocumentObject*>& objs, Base::Writer& writer) const;

    /**
     * @brief Save the document to a file.
     *
     * @param[in] filename The name of the file to save to.
     * @return True if the document was saved successfully.
     * @throw Base::FileException if the file could not be written.
     */
    bool saveToFile(const char* filename) const;

    DocumentSaveOutcome saveWithOutcomeImpl(DocumentSaveIntent intent,
                                            const std::string& path,
                                            bool forceWrite,
                                            bool adoptIdentity,
                                            bool captureErrors,
                                            bool overwriteDestination = true,
                                            std::string expectedDestinationSha256 = {});
    DocumentSaveOutcome saveCopyWithOutcomeImpl(const std::string& path, bool captureErrors);
    void ensureCollaborationSaveAllowed() const;
    void prepareCanonicalSaveMetadata();
    void establishCanonicalSavepoint(std::array<std::uint64_t, 6> tokens,
                                     bool clearFailure,
                                     std::string canonicalPath,
                                     std::string canonicalFileSha256 = {}) noexcept;
    void restoreTransactionFileState(int transactionId, bool after);
    void discardTransactionFileState(int transactionId);
    [[nodiscard]] bool shouldTrackFileChange(const Property* property) const;
    void emitFileChangeStateIfChanged(DocumentFileState previousState,
                                      DocumentFileChanges previousChanges,
                                      bool previousFailure,
                                      bool persistentMutation = false) noexcept;
    void onPropertyStatusChanged(const Property& property, unsigned long oldStatus) override;

    /**
     * @brief Count the object of a given type.
     *
     * @param[in] typeId The type to count.
     * @return The number of objects of the given type.
     */
    int countObjectsOfType(const Base::Type& typeId) const;

    void onBeforeChange(const Property* prop) override;
    void onChanged(const Property* prop) override;

    /**
     * @brief Notify the document that a property is about to be changed.
     *
     * @param[in] Who The object whose property is about to be changed.
     * @param[in] What The property that is about to be changed.
     */
    void onBeforeChangeProperty(const TransactionalObject* Who, const Property* What);

    /**
     * @brief Notify the document that a property has changed.
     *
     * @param[in] Who The object whose property has changed.
     * @param[in] What The property that has changed.
     */
    void onChangedProperty(const DocumentObject* Who, const Property* What);

    /**
     * @brief Recompute a single object.
     * @param[in] Feat The object to recompute.
     * @return 0 if succeeded, 1 if failed, -1 if aborted by user.
     */
    int _recomputeFeature(DocumentObject* Feat);

    /// Clear the redos.
    void _clearRedos();

    /**
     * @brief Get the name of the transient directory for a given UUID and filename.
     *
     * @param[in] uuid The UUID of the document.
     * @param[in] filename The name of the file.
     *
     * @return The name of the transient directory.
     */
    std::string getTransientDirectoryName(const std::string& uuid,
                                          const std::string& filename) const;

    /**
     * @brief Open a new command Undo/Redo.
     *
     * A UTF-8 name can be specified
     *
     * @param name: transaction name
     * @param id: transaction ID, if 0 then the ID is auto generated.
     *
     * @return: Return the ID of the new transaction.
     *
     * This function creates an actual transaction regardless of Application
     * AutoTransaction setting.
     */
    int _openTransaction(std::string name = "",
                         int id = 0,
                         bool preserveRedoHistory = false);
    /**
     * @brief Commit the Command transaction.
     *
     * This method is internally called by Application to commit the Command
     * transaction.
     *
     * @param notify If true, notify the application to close the transaction.
     */
    bool _commitTransaction(bool notify = false, bool retainUndoHistory = true);
    /**
     * @brief Abort the running transaction.
     *
     * This method is internally called by Application to abort the running
     * transaction.
     */
    void _abortTransaction();

private:
    void beginCollaborationAtomicPresentationAuditImpl(
        std::vector<CollaborationAtomicPresentationWrite> allowedWrites,
        bool readOnly,
        bool preparedOwner);
    void endCollaborationAtomicPresentationAuditImpl(bool preparedOwner) noexcept;
    void beginCollaborationPreparedAtomicPresentationAudit(
        std::vector<CollaborationAtomicPresentationWrite> allowedWrites);
    void beginCollaborationPreparedReadOnlyPostconditionAudit();
    void endCollaborationPreparedAtomicPresentationAudit() noexcept;
    void emitCollaborationBecameStable() const;
    [[nodiscard]] bool collaborationStableNotificationActive() const noexcept;
    [[nodiscard]] bool collaborationPendingRemovalProcessing() const noexcept;

    Internal::DocumentFileReplacementResult saveToFileWithPolicy(
        const char* filename,
        std::array<std::uint64_t, 6>* serializedFileTokens,
        DocumentSaveIntent intent,
        bool overwriteDestination,
        const std::string& expectedDestinationSha256,
        const std::string& forbiddenAliasPath) const;

    enum class CollaborationStructuralMutationKind
    {
        Restricted,
        Object,
        DynamicPropertyOnNewObject
    };
    class AppExport CollaborationStructuralMutationGrant final
    {
    public:
        explicit CollaborationStructuralMutationGrant(Document& document);
        ~CollaborationStructuralMutationGrant();

        CollaborationStructuralMutationGrant(
            const CollaborationStructuralMutationGrant&) = delete;
        CollaborationStructuralMutationGrant& operator=(
            const CollaborationStructuralMutationGrant&) = delete;

    private:
        Document& _document;
    };

    class CollaborationDeferredRecomputeFence final
    {
    public:
        explicit CollaborationDeferredRecomputeFence(Document& document);
        ~CollaborationDeferredRecomputeFence();

        CollaborationDeferredRecomputeFence(
            const CollaborationDeferredRecomputeFence&) = delete;
        CollaborationDeferredRecomputeFence& operator=(
            const CollaborationDeferredRecomputeFence&) = delete;

    private:
        Document& _document;
    };

    class AppExport CollaborationDerivedRecomputeGrant final
    {
    public:
        explicit CollaborationDerivedRecomputeGrant(Document& document);
        ~CollaborationDerivedRecomputeGrant();

        CollaborationDerivedRecomputeGrant(
            const CollaborationDerivedRecomputeGrant&) = delete;
        CollaborationDerivedRecomputeGrant& operator=(
            const CollaborationDerivedRecomputeGrant&) = delete;

    private:
        Document& _document;
    };

    class CollaborationRecomputeStableNotificationDeferral final
    {
    public:
        explicit CollaborationRecomputeStableNotificationDeferral(Document& document);
        ~CollaborationRecomputeStableNotificationDeferral();

        CollaborationRecomputeStableNotificationDeferral(
            const CollaborationRecomputeStableNotificationDeferral&) = delete;
        CollaborationRecomputeStableNotificationDeferral& operator=(
            const CollaborationRecomputeStableNotificationDeferral&) = delete;

    private:
        Document& _document;
    };

    class AppExport CollaborationImportDeferralScope final
    {
    public:
        CollaborationImportDeferralScope(
            Document& document,
            std::shared_ptr<Internal::CollaborationImportReplay> replay);
        ~CollaborationImportDeferralScope();

        CollaborationImportDeferralScope(
            const CollaborationImportDeferralScope&) = delete;
        CollaborationImportDeferralScope& operator=(
            const CollaborationImportDeferralScope&) = delete;

    private:
        Document& _document;
    };

    class InternalTransactionLockScope final
    {
    public:
        explicit InternalTransactionLockScope(Document& document);
        ~InternalTransactionLockScope();

        InternalTransactionLockScope(const InternalTransactionLockScope&) = delete;
        InternalTransactionLockScope& operator=(const InternalTransactionLockScope&) = delete;

    private:
        Document& _document;
    };

    class AppExport CollaborationSpreadsheetRecomputeSchemaScope final
    {
    public:
        CollaborationSpreadsheetRecomputeSchemaScope(
            Document* document,
            DocumentObject& object);
        ~CollaborationSpreadsheetRecomputeSchemaScope();

        CollaborationSpreadsheetRecomputeSchemaScope(
            const CollaborationSpreadsheetRecomputeSchemaScope&) = delete;
        CollaborationSpreadsheetRecomputeSchemaScope& operator=(
            const CollaborationSpreadsheetRecomputeSchemaScope&) = delete;

    private:
        Document* _document {nullptr};
    };

    /**
     * Whole-command writer exclusion held across revision-fence validation and
     * command effects. Acquisition is nonblocking: a command that overlaps an
     * active property setter or writer span is refused without effects.
     */
    class AppExport WriterExclusionScope final
    {
    public:
        explicit WriterExclusionScope(Document& document);
        ~WriterExclusionScope() noexcept;

        WriterExclusionScope(const WriterExclusionScope&) = delete;
        WriterExclusionScope& operator=(const WriterExclusionScope&) = delete;

        /** Reassign an acquired exclusion to the thread running a marshalled effect. */
        void transferToCurrentThread() noexcept;

        [[nodiscard]] bool acquired() const noexcept { return _acquired; }

    private:
        std::shared_ptr<DocumentWriterGate> _gate;
        bool _acquired {false};
    };

    /**
     * Cooperative writer span held by ordinary property setters and
     * participating Spreadsheet writers. Non-owner spans are refused while a
     * command holds WriterExclusionScope; same-thread spans reenter the owning
     * command's own effects.
     */
    class AppExport WriterSpanScope final
    {
    public:
        explicit WriterSpanScope(Document* document);
        explicit WriterSpanScope(Document& document);
        ~WriterSpanScope() noexcept;

        WriterSpanScope(const WriterSpanScope&) = delete;
        WriterSpanScope& operator=(const WriterSpanScope&) = delete;

    private:
        std::shared_ptr<DocumentWriterGate> _gate;
    };

    std::recursive_mutex& collaborationCommitMutex() noexcept;
    void bindCollaborationOwnerThread(std::thread::id threadId) noexcept;
    [[nodiscard]] bool collaborationStableReadBlocked() const noexcept;
    [[nodiscard]] bool collaborationRecomputeCaptureBlocked() const noexcept;
    /** As above, but tolerating an undo transaction the caller already holds,
     * because a recompute commits in a nested transaction of its own. */
    [[nodiscard]] bool collaborationNestedRecomputeCaptureBlocked() const noexcept;
    [[nodiscard]] bool collaborationLifecycleMutationBlocked() const noexcept;
    void beginCollaborationStableReadCapture();
    void finishCollaborationStableReadCapture() noexcept;
    [[nodiscard]] bool collaborationCommitPoisoned() const noexcept;
    [[nodiscard]] const char* collaborationCommitPoisonDiagnostic() const noexcept;
    void poisonCollaborationCommit(const char* diagnostic) noexcept;
    void ensureCollaborationStructuralMutationAllowed(
        CollaborationStructuralMutationKind kind =
            CollaborationStructuralMutationKind::Restricted,
        const char* mutation = nullptr) const;
    void ensureCollaborationDynamicPropertyMutationAllowed(
        const DocumentObject& object,
        short propertyType) const;
    void ensureCollaborationDynamicPropertyRemovalAllowed(
        const DocumentObject& object,
        const Property* property) const;
    void recordCollaborationObservedStructuralEffects(
        const std::vector<DocumentRevisionPublicationRequest>& effects);
    void recordCollaborationObservedStructuralMutation(
        const PropertyContainer& container);
    [[nodiscard]] CollaborationStructuralMutationGrant
    openCollaborationStructuralMutationGrant();
    [[nodiscard]] CollaborationDeferredRecomputeFence
    openCollaborationDeferredRecomputeFence();
    [[nodiscard]] CollaborationDerivedRecomputeGrant
    openCollaborationDerivedRecomputeGrant();
    [[nodiscard]] CollaborationRecomputeStableNotificationDeferral
    openCollaborationRecomputeStableNotificationDeferral();
    [[nodiscard]] bool collaborationDerivedRecomputeGranted() const noexcept;
    [[nodiscard]] bool collaborationStructuralImportDeferralRequired() const noexcept;
    [[nodiscard]] bool collaborationImportBoundaryActive() const noexcept;
    [[nodiscard]] CollaborationImportDeferralScope
    openCollaborationImportDeferralScope(
        std::shared_ptr<Internal::CollaborationImportReplay> replay);
    [[nodiscard]] std::vector<DocumentRevisionPublicationRequest>
    takeCollaborationObservedStructuralEffects();
    void ensureCollaborationTransactionControlAllowed() const;
    [[nodiscard]] int openCompatibilityTransactionImpl(TransactionName name, int tid);
    [[nodiscard]] int setActiveCompatibilityTransactionImpl(TransactionName name, int tid);
    void commitCompatibilityTransactionImpl();
    void abortCompatibilityTransactionImpl() const;
    [[nodiscard]] bool undoCompatibilityTransactionImpl(int id);
    [[nodiscard]] bool redoCompatibilityTransactionImpl(int id);
    void clearCompatibilityTransactionHistoryImpl();
    [[nodiscard]] bool commitApplicationTransactionThroughCoordinator();
    void abortApplicationTransactionThroughCoordinator();
    void lockTransactionInternal();
    void unlockTransactionInternal();
    /** The id openCollaborationCommitTransaction() should open its transaction
     * under: 0 to mint a fresh one, or the caller's parked booked id when this
     * nested commit has nothing parked to fold into and must become the
     * caller's own transaction instead. */
    [[nodiscard]] int nestedCommitTransactionId() const noexcept;
    int openCollaborationCommitTransaction(std::string name, bool retainUndoHistory);
    bool commitCollaborationCommitTransaction(bool retainUndoHistory);
    void applyCollaborationRecomputeFailure(DocumentObject& object,
                                            std::string_view diagnostic);
    void setCollaborationRevisionPublicationSuppressed(bool suppressed) noexcept;
    void beginCollaborationCommitNotificationBarrier();
    void prepareCollaborationCommitFinalization();
    void finishCollaborationCommitNotificationBarrier(bool committed) noexcept;
    void enqueueDeferredExternalRecompute(const CollaborationDeferredExternalRecompute& record) noexcept;
    static void executeDeferredExternalRecompute(
        const CollaborationDeferredExternalRecompute& record);
    static void poisonDeferredExternalRecomputeSource(
        const CollaborationDeferredExternalRecompute& record) noexcept;
    void emitCollaborationObjectBeforeChange(DocumentObject& object, const Property& property);
    void emitCollaborationObjectEarlyChanged(DocumentObject& object, const Property& property);
    void emitCollaborationObjectChanged(DocumentObject& object, const Property& property);
    void emitCollaborationPropertyChanged(Property& property);
    void emitCollaborationTouchedObject(DocumentObject& object);
    void emitCollaborationRelabelObject(DocumentObject& object);
    void emitCollaborationNewObject(DocumentObject& object);
    void emitCollaborationDeletedObject(DocumentObject& object);
    void emitCollaborationTransactionAppendObject(DocumentObject& object,
                                                  Transaction* transaction);
    void emitCollaborationTransactionRemoveObject(DocumentObject& object,
                                                  Transaction* transaction);
    void emitCollaborationActivatedObject(DocumentObject& object);
    // Creation-notification lifetime pin, counted so a nested addition of the
    // same object (for example an undo restoring it) cannot release the outer
    // notification's pin early.
    void retainObjectDuringCreationNotification(const DocumentObject* object);
    void releaseObjectDuringCreationNotification(const DocumentObject* object);
    [[nodiscard]] bool isObjectDeliveringCreationNotification(
        const DocumentObject* object) const;
    // Transaction retirement hands a pinned detached object to the document so
    // the creation observers can finish before it is destroyed.
    [[nodiscard]] bool retainRetiredObjectDuringCreationNotification(
        DocumentObject* object);
    void emitCollaborationAppendDynamicProperty(Property& property);
    void emitCollaborationChangePropertyEditor(const Property& property);
    [[nodiscard]] bool discardCollaborationTransientObjectNotifications(
        const DocumentObject* object, const PropertyContainer* container);
    void finalizeDetachedRecompute(const DocumentRecomputeSnapshot& snapshot);
    void finalizeEmptyDetachedRecompute();
    void finalizeCollaborationRecomputeTeardown();
    CollaborationRollbackResult rollbackCollaborationTransaction() noexcept;
    void changePropertyOfObject(TransactionalObject* obj, const Property* prop,
                                const std::function<void()>& changeFunc);
    [[nodiscard]] Base::ScopeGuard setDefiningTransaction();

private:
    friend class DocInfo;
    friend class PropertyXLink;

    class RecomputeDependencyRead;
    [[nodiscard]] bool collaborationStableReadBoundaryBlocked() const noexcept;
    // Caller holds a lifetime pin for the source document.
    [[nodiscard]] std::unique_lock<std::recursive_mutex> tryAcquireRecomputeSourceLock();
    [[nodiscard]] bool recomputeSourceReadBlocked() const;
    [[nodiscard]] bool recomputeDependencyGraphTouched() const;
    [[nodiscard]] bool mustExecuteWithAdmission(
        const std::function<bool(const DocumentObject*)>& admit) const;
    static std::vector<DocumentObject*> getDependencyListWithAdmission(
        const std::vector<DocumentObject*>& objects, int options,
        const std::function<bool(const DocumentObject*)>& admit);

    class ModelReadScope
    {
    public:
        ModelReadScope(Document& document, const char* busyMessage);
        ~ModelReadScope();

    private:
        Document& document;
        std::unique_lock<std::recursive_mutex> commitLock;
    };


    class XLinkObjectRead
    {
    public:
        XLinkObjectRead(Document& document,
                        std::shared_ptr<void> pin,
                        std::shared_ptr<Internal::RecomputeBacklinkTarget> target);
        ~XLinkObjectRead();

        XLinkObjectRead(const XLinkObjectRead&) = delete;
        XLinkObjectRead& operator=(const XLinkObjectRead&) = delete;

        [[nodiscard]] DocumentObject* object() const noexcept;

    private:
        Document& document;
        std::shared_ptr<void> pin;
        std::shared_ptr<Internal::RecomputeBacklinkTarget> target;
    };

    class XLinkObjectTransition
    {
    public:
        explicit XLinkObjectTransition(Document& document);
        explicit XLinkObjectTransition(Internal::RecomputeBacklinkTarget& target);
        ~XLinkObjectTransition();

        XLinkObjectTransition(const XLinkObjectTransition&) = delete;
        XLinkObjectTransition& operator=(const XLinkObjectTransition&) = delete;

    private:
        XLinkObjectTransition(const std::size_t& readerCount,
                              bool& transitionInProgress,
                              const char* message);

        bool& active;
    };

    // Caller holds recomputeBacklinkMutex().
    void requireReadableXLinkObjectsLocked() const;
    [[nodiscard]] std::unique_ptr<XLinkObjectRead> readXLinkObject(std::string_view name);
    [[nodiscard]] std::unique_ptr<XLinkObjectRead> readAttachedXLinkObject(
        const Internal::RecomputeObjectAttachment& attachment, const DocumentObject* expected);
    [[nodiscard]] std::unique_ptr<XLinkObjectRead> admitXLinkObjectLocked(
        const std::shared_ptr<void>& pin, std::shared_ptr<Internal::RecomputeBacklinkTarget> target);

    class LinkSearchReads;

    [[nodiscard]] static std::unique_ptr<XLinkObjectRead>
    readAttachedObject(const Internal::RecomputeObjectAttachment& attachment,
                       const DocumentObject* expected);
    [[nodiscard]] static std::unique_ptr<XLinkObjectRead>
    readAttachedObject(const DocumentObject* object);
    void visitLinksTo(
        const DocumentObject* object, int options, int maxCount,
        const std::function<void(const std::set<DocumentObject*>&)>& visitor) const;
    void visitRootObjects(
        bool ignoreLinks, const std::function<void(const std::vector<DocumentObject*>&)>& visitor) const;
    void collectLinksTo(
        std::set<DocumentObject*>& links, const DocumentObject* object, int options, int maxCount,
        const std::vector<DocumentObject*>& candidates,
        const std::function<bool(const DocumentObject*)>& admit) const;
    void clearObjectDependenciesForDocumentTeardown();

    // # Data Member of the document
    // +++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++
    std::list<Transaction*> mUndoTransactions;
    std::map<int, Transaction*> mUndoMap;
    std::list<Transaction*> mRedoTransactions;
    std::map<int, Transaction*> mRedoMap;

    void storeDocumentStringProperty(const PropertyString& property,
                                     std::string& value,
                                     std::string& replacement);

    struct DocumentP* d;

    std::string oldLabel;
    std::string myName;
    bool autoCreated;    // Flag to know if the document was automatically created at startup
};

template<typename T>
inline std::vector<T*> Document::getObjectsOfType() const
{
    std::vector<T*> type;
    const std::vector<DocumentObject*> obj = this->getObjectsOfType(T::getClassTypeId());
    type.reserve(obj.size());
    for (auto it : obj) {
        type.push_back(static_cast<T*>(it));
    }
    return type;
}

template<typename T>
inline int Document::countObjectsOfType() const
{
    static_assert(std::is_base_of_v<DocumentObject, T>,
                  "T must be derived from App::DocumentObject");
    return this->countObjectsOfType(T::getClassTypeId());
}

template<typename T>
T* Document::addObject(const char* pObjectName, bool isNew, const char* viewType, bool isPartial)
{
    static_assert(std::is_base_of<DocumentObject, T>::value, "T must be derived from DocumentObject");
    return static_cast<T*>(addObject(T::getClassName(), pObjectName, isNew, viewType, isPartial));
}

}  // namespace App

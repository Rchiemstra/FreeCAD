# SPDX-License-Identifier: LGPL-2.1-or-later

from __future__ import annotations

from Base.Metadata import constmethod, typing_only
from PropertyContainer import PropertyContainer
from DocumentObject import DocumentObject
from DocumentSettings import DocumentSettings
from DocumentCommandHandle import DocumentCommandHandle
from RecomputeHandle import RecomputeHandle
from typing import TYPE_CHECKING, Final, Literal, overload, Union
from collections.abc import Callable, Sequence

if TYPE_CHECKING:
    from FreeCAD import _CompatibilityMutationResult, _CompatibilityMutationWaitHandle


class Document(PropertyContainer):
    """
    This is the Document class.
    """

    DependencyGraph: Final[str] = ""
    """The dependency graph as GraphViz text"""

    ActiveObject: Final[DocumentObject] = None
    """The last created object in this document"""

    Objects: Final[list[DocumentObject]] = []
    """The list of objects in this document"""

    TopologicalSortedObjects: Final[list[DocumentObject]] = []
    """The list of objects in this document in topological sorted order"""

    RootObjects: Final[list[DocumentObject]] = []
    """The list of root objects in this document"""

    RootObjectsIgnoreLinks: Final[list[DocumentObject]] = []
    """The list of root objects in this document ignoring references from links."""

    UndoMode: int = 0
    """The Undo mode of the Document (0 = no Undo, 1 = Undo/Redo)"""

    UndoRedoMemSize: Final[int] = 0
    """The size of the Undo stack in byte"""

    UndoCount: Final[int] = 0
    """Number of possible Undos"""

    RedoCount: Final[int] = 0
    """Number of possible Redos"""

    UndoNames: Final[list[str]] = []
    """A list of Undo names"""

    RedoNames: Final[list[str]] = []
    """A List of Redo names"""

    Name: Final[str] = ""
    """The internal name of the document"""

    RecomputesFrozen: bool = False
    """Returns or sets if automatic recomputes for this document are disabled."""

    HasPendingTransaction: Final[bool] = False
    """Check if there is a pending transaction"""

    InList: Final[list[Document]] = []
    """A list of all documents that link to this document."""

    OutList: Final[list[Document]] = []
    """A list of all documents that this document links to."""

    Restoring: Final[bool] = False
    """Indicate if the document is restoring"""

    Partial: Final[bool] = False
    """Indicate if the document is partially loaded"""

    Importing: Final[bool] = False
    """Indicate if the document is importing. Note the document will also report Restoring while importing"""

    Recomputing: Final[bool] = False
    """Indicate if the document is recomputing"""

    Transacting: Final[bool] = False
    """Indicate whether the document is undoing/redoing"""

    OldLabel: Final[str] = ""
    """Contains the old label before change"""

    Temporary: Final[bool] = False
    """Check if this is a temporary document"""

    def save(self) -> None:
        """
        Save the document to disk.
        """
        ...

    def saveAsync(self, path: str = "", overwrite: bool = True, /) -> DocumentCommandHandle:
        """Submit save or save-as without waiting and return a non-blocking command handle."""
        ...

    def saveWithOutcome(self) -> dict[str, object]:
        """Save canonically and report whether bytes were written or unchanged."""
        ...

    def forceSave(self) -> dict[str, object]:
        """Rewrite the canonical file even when no persistent changes are pending."""
        ...

    def saveAs(self, path: str, /) -> None:
        """
        Save the document under a new name to disk.
        """
        ...

    def saveAsWithPolicy(self, path: str, overwrite: bool = False, /) -> dict[str, object]:
        """Save As using FreeCAD's native destination overwrite policy."""
        ...

    def saveAsWithOutcome(
        self,
        path: str,
        overwrite: bool = False,
        expected_destination_sha256: str = "",
        /,
    ) -> dict[str, object]:
        """Save As using native no-clobber/CAS policy and return a structured outcome."""
        ...

    def saveCopy(self, path: str, /) -> None:
        """
        Save a copy of the document under a new name to disk.
        """
        ...

    def saveCopyWithOutcome(self, path: str, /) -> dict[str, object]:
        """Always write a copy without clearing canonical pending changes."""
        ...

    def hasPendingFileChanges(self) -> bool:
        """Return whether canonical persistent content differs from its savepoint."""
        ...

    def getFileChangeState(self) -> dict[str, object]:
        """Return authoritative file state, categories, path, and save-failure overlay."""
        ...

    def getMutationReadiness(self) -> dict[str, object]:
        """Return readiness, stable-event capability, pending_removal, and transient blockers."""
        ...

    def canWriteRecoverySnapshot(self) -> bool:
        """
        Return whether the document is in an App-side state that allows writing
        a recovery snapshot.

        This does not account for GUI-only constraints such as an active Gui
        transaction.
        """
        ...

    def load(self, path: str, /) -> None:
        """
        Load the document from the given path.
        """
        ...

    def restore(self) -> None:
        """
        Restore the document from disk
        """
        ...

    def isSaved(self) -> bool:
        """
        Checks if the document is saved
        """
        ...

    def getProgramVersion(self) -> str:
        """
        Get the program version that a project file was created with
        """
        ...

    def getFileName(self) -> str:
        """
        For a regular document it returns its file name property.
        For a temporary document it returns its transient directory.
        """
        ...

    @constmethod
    def settings(self, namespace: str, /) -> DocumentSettings:
        """
        Return document-persisted settings for a namespace backed by this document's Meta map.

        The namespace may contain dot-separated identifier segments.
        """
        ...

    def getUniqueObjectName(self, objName: str, /) -> str:
        """
        Return the same name, or the name made unique, for Example Box -> Box002 if there are conflicting name
        already in the document.

        Args:
            objName: Object name candidate.

        Returns:
            Unique object name based on objName.
        """
        ...

    def mergeProject(self, path: str, /) -> None:
        """
        Merges this document with another project file.
        """
        ...

    def exportGraphviz(self, path: str = ..., /) -> str | None:
        """
        Export the dependencies of the objects as graph.

        If path is passed, graph is written to it. if not a string is returned.
        """
        ...

    def openTransaction(self, name: str = ..., /) -> None:
        """
        Open a new Undo/Redo transaction.

        In the GUI, call from the GUI or document owner thread; other threads
        raise DocumentWouldBlock rather than wait for the owner.

        This function no long creates a new transaction, but calls
        FreeCAD.setActiveTransaction(name) instead, which will auto creates a
        transaction with the given name when any change happened in any opened document.
        If more than one document is changed, all newly created transactions will have
        the same internal ID and will be undo/redo together.
        """
        ...

    def abortTransaction(self) -> None:
        """
        Abort an Undo/Redo transaction (rollback).

        In the GUI, call from the GUI or document owner thread; other threads
        raise DocumentWouldBlock rather than wait for the owner.
        """
        ...

    def commitTransaction(self) -> None:
        """
        Commit an Undo/Redo transaction.

        In the GUI, call from the GUI or document owner thread; other threads
        raise DocumentWouldBlock rather than wait for the owner.
        """
        ...

    def beginEditSession(self, actor_id: str, /) -> dict[str, object]:
        """Start an advisory collaboration edit session."""
        ...

    def collaborationIdentity(self, /) -> dict[str, object]:
        """Read the live document instance id, lifecycle epoch, and lifecycle state."""
        ...

    def captureSemanticRevisions(
        self,
        revision_keys: Sequence[dict[str, str]],
        /,
    ) -> dict[str, object]:
        """Capture semantic revisions without minting an edit session."""
        ...

    def snapshotForEdit(
        self,
        session_id: str,
        revision_keys: Sequence[dict[str, str]],
        /,
    ) -> dict[str, object]:
        """Capture pointer-free semantic revisions for an active edit session."""
        ...

    def prepareEdit(
        self,
        session_id: str,
        operation_id: str,
        operation_type: str,
        arguments: dict[str, str],
        provenance: str = "python",
        /,
    ) -> object:
        """Prepare a registered native operation and return an opaque immutable handle."""
        ...

    def prepareEditWithExpectedRevisions(
        self,
        session_id: str,
        operation_id: str,
        operation_type: str,
        arguments: dict[str, str],
        expected_revisions: Sequence[dict[str, object]],
        provenance: str = "python",
        /,
    ) -> object:
        """Prepare using begin-time expected revisions for fenced semantic keys."""
        ...

    def prepareEditAsync(
        self,
        session_id: str,
        operation_id: str,
        operation_type: str,
        arguments: dict[str, str],
        provenance: str = "python",
        /,
    ) -> int:
        """Submit detached preparation and return its opaque numeric execution ID."""
        ...

    def preparedEditStatus(self, execution_id: int, /) -> dict[str, object] | None:
        """Return copied status for a pending detached preparation, or None when unknown."""
        ...

    def cancelPreparedEdit(self, execution_id: int, /) -> bool:
        """Request cooperative cancellation of a detached preparation."""
        ...

    def takePreparedEdit(
        self,
        session_id: str,
        execution_id: int,
        /,
    ) -> dict[str, object] | None:
        """Take a terminal result, optionally containing an opaque prepared-edit handle."""
        ...

    def commitEdit(
        self,
        session_id: str,
        prepared_edit: object,
        /,
    ) -> dict[str, object]:
        """Commit a prepared edit and return a structured terminal result."""
        ...

    def commitEditAsync(
        self,
        session_id: str,
        prepared_edit: object,
        /,
    ) -> DocumentCommandHandle:
        """Submit a pointer-free prepared-edit command without waiting.

        Raises when the prepared edit cannot be encoded with non-empty copied
        property payloads for every affected property.
        """
        ...

    def commitCompatibilityMutation(
        self,
        callback: Callable[[], object],
        /,
        *,
        structural: bool = False,
        recompute: bool = True,
        postcondition: Callable[[], object] | None = None,
        object_name: str | None = None,
        label: str | None = None,
    ) -> dict[str, object]:
        """Commit one synchronous compatibility mutation.

        Object creation and removal require the explicit ``structural=True`` scope.
        ``object_name`` selects Gui-parity ObjectModel publication for that object.
        ``recompute=False`` preserves pending recompute work for recovery mutations.
        The optional postcondition runs after recompute and before publication;
        a false result rolls back.
        ``label`` names the undo transaction; by default it is named after the
        operation id.
        """
        ...

    if TYPE_CHECKING:
        @typing_only
        def commitCompatibilityMutationAsync(
            self,
            callback: Callable[[], object],
            /,
            *,
            structural: bool = False,
            recompute: bool = True,
            postcondition: Callable[[], object] | None = None,
            object_name: str | None = None,
            label: str | None = None,
        ) -> _CompatibilityMutationResult | _CompatibilityMutationWaitHandle:
            """Submit a mutation and return its result or a foreign-thread wait handle.

            For an unmodified return value, test ``"status" not in result``
            for the wait handle and ``"wait" not in result`` for the immediate
            result. Both guards narrow in mypy and pyright. Do not mutate either
            dictionary before the checks.

            The wait handle also represents dispatch rejection; its state does not
            guarantee acceptance. Call wait off the GUI thread, with an optional
            positional timeout in seconds, to retrieve the result. A timeout raises
            TimeoutError without consuming the result; retrieval consumes it once.
            Callback and postcondition exceptions propagate unless rollback failed.
            """
            ...
    else:
        def commitCompatibilityMutationAsync(
            self,
            callback: Callable[[], object],
            /,
            *,
            structural: bool = False,
            recompute: bool = True,
            postcondition: Callable[[], object] | None = None,
            object_name: str | None = None,
            label: str | None = None,
        ) -> DocumentCommandHandle:
            """Submit one compatibility mutation without waiting.

            Raises when the callback cannot be encoded as a pointer-free document command.
            ``label`` names the undo transaction, as for commitCompatibilityMutation.
            """
            ...

    def cancelEdit(
        self,
        session_id: str,
        reason: str = "cancelled by caller",
        /,
    ) -> bool:
        """Advisorially cancel an edit session."""
        ...

    def editSessionStatus(self, session_id: str, /) -> dict[str, object] | None:
        """Return advisory session metadata, or None when the ID is unknown."""
        ...

    def addObject(
        self,
        type: str,
        name: str = ...,
        objProxy: object | None = None,
        viewProxy: object | None = None,
        attach: bool = False,
        viewType: str = ...,
    ) -> DocumentObject:
        """
        Add an object to document.

        In the GUI, call from the GUI or document owner thread; other threads
        are refused.

        Args:
            type: the type of the document object to create.
                  Call method supportedTypes() to get a list of possible values.
            name: the optional name of the new object.
            objProxy: the Python binding object to attach to the new document object.
            viewProxy: the Python binding object to attach the view provider of this object.
            attach: if True, then bind the document object first before adding to the document
                    to allow Python code to override view provider type. Once bound, and before adding to
                    the document, it will try to call Python binding object's attach(obj) method.
            viewType: override the view provider type directly, only effective when attach is False.
        """
        ...

    def addProperty(
        self,
        type: str,
        name: str,
        group: str = "",
        doc: str = "",
        attr: int = 0,
        read_only: bool = False,
        hidden: bool = False,
        locked: bool = False,
        enum_vals: list[str] | None = None,
    ) -> Document:
        """
        Add a generic property.

        Args:
            type: The type of the property to add.
            name: The name of the property.
            group: The group to which the property belongs. Defaults to "".
            doc: The documentation string for the property. Defaults to "".
            attr: Attribute flags for the property. Defaults to 0.
            read_only: Whether the property is read-only. Defaults to False.
            hidden: Whether the property is hidden. Defaults to False.
            locked: Whether the property is locked. Defaults to False.

        Returns:
            The document instance with the added property.
        """
        ...

    def removeProperty(self, name: str, /) -> bool:
        """
        Remove a generic property.

        Note, you can only remove user-defined properties but not built-in ones.
        """
        ...

    def removeObject(self, object: str | DocumentObject, /) -> None:
        """
        Remove an object from the document.

        In the GUI, call from the GUI or document owner thread; other threads
        are refused.
        """
        ...

    @overload
    def copyObject(
        self,
        object: Sequence[DocumentObject],
        recursive: bool = False,
        return_all: bool = False,
    ) -> tuple[DocumentObject, ...]: ...

    @overload
    def copyObject(
        self,
        object: DocumentObject,
        recursive: bool = False,
        return_all: Literal[False] = False,
    ) -> DocumentObject: ...

    @overload
    def copyObject(
        self,
        object: DocumentObject,
        recursive: bool = False,
        return_all: Literal[True] = True,
    ) -> DocumentObject | tuple[DocumentObject, ...]: ...

    def copyObject(
        self,
        object: DocumentObject | Sequence[DocumentObject],
        recursive: bool = False,
        return_all: bool = False,
    ) -> DocumentObject | tuple[DocumentObject, ...]:
        """
        Copy an object or objects from another document to this document.

        Args:
            object: can either be a single object or sequence of objects
            recursive: if True, also recursively copies internal objects
            return_all: if True, returns all copied objects, or else return only the copied
                        object corresponding to the input objects.
        """
        ...

    def moveObject(
        self,
        object: DocumentObject,
        with_dependencies: bool = False,
        /,
    ) -> DocumentObject:
        """
        Transfers an object from another document to this document.

        Args:
            object: can either a single object or sequence of objects
            with_dependencies: if True, all internal dependent objects are copied too.
        """
        ...

    def importLinks(
        self,
        source: DocumentObject | Sequence[DocumentObject] | None = None,
        /,
    ) -> tuple[DocumentObject, ...]:
        """
        Import any externally linked object given a list of objects in
        this document.  Any link type properties of the input objects
        will be automatically reassigned to the imported object

        If no object is given as input, it import all externally linked
        object of this document.
        """
        ...

    def undo(self) -> None:
        """
        Undo one transaction
        """
        ...

    def undoAsync(self) -> DocumentCommandHandle:
        """Submit undo without waiting and return a non-blocking command handle."""
        ...

    def redo(self) -> None:
        """
        Redo a previously undone transaction
        """
        ...

    def redoAsync(self) -> DocumentCommandHandle:
        """Submit redo without waiting and return a non-blocking command handle."""
        ...

    def closeAsync(self) -> DocumentCommandHandle:
        """Submit document close without waiting and return a non-blocking command handle."""
        ...

    def clearUndos(self) -> None:
        """
        Clear the undo stack of the document
        """
        ...

    def clearDocument(self) -> None:
        """
        Clear the whole document
        """
        ...

    def setClosable(self, closable: bool, /) -> None:
        """
        Set a flag that allows or forbids to close a document
        """
        ...

    def isClosable(self) -> bool:
        """
        Check if the document can be closed. The default value is True
        """
        ...

    def setAutoCreated(self, autoCreated: bool, /) -> None:
        """
        Set a flag that indicates if a document is autoCreated
        """
        ...

    def isAutoCreated(self) -> bool:
        """
        Check if the document is autoCreated. The default value is False
        """
        ...

    def recompute(
        self,
        objs: Sequence[DocumentObject] = None,
        force: bool = False,
        check_cycle: bool = False,
        /,
    ) -> int:
        """
        Recompute the document and returns the amount of recomputed features.
        """
        ...

    def recomputeAsync(
        self,
        objs: Sequence[DocumentObject] = None,
        force: bool = False,
        check_cycle: bool = False,
        /,
    ) -> Union[RecomputeHandle, DocumentCommandHandle]:
        """
        Submit the same isolated recompute used by recompute() and return immediately.

        Use RecomputeHandle.status() for observation-only progress on the GUI thread.
        Call wait() only off the GUI thread when a blocking compatibility wait is required.
        """
        ...

    def mustExecute(self) -> bool:
        """
        Check if any object must be recomputed
        """
        ...

    def purgeTouched(self) -> None:
        """
        Purge the touched state of all objects
        """
        ...

    def isTouched(self) -> bool:
        """
        Check if any object is in touched state
        """
        ...

    def getObject(self, name: str | int, /) -> DocumentObject | None:
        """
        Return the object with the given name or ID, or None if it does not exist.
        """
        ...

    def getObjectsByLabel(self, label: str, /) -> list[DocumentObject]:
        """
        Return the objects with the given label name.

        NOTE: It's possible that several objects have the same label name.
        """
        ...

    def findObjects(
        self,
        Type: str = ...,
        Name: str = ...,
        Label: str = ...,
    ) -> list[DocumentObject]:
        """
        Return a list of objects that match the specified type, name or label.

        Name and label support regular expressions. All parameters are optional.

        Args:
            Type: Type of the feature.
            Name: Name
            Label: Label
        """
        ...

    def getLinksTo(
        self,
        obj: DocumentObject | None = None,
        options: int = 0,
        maxCount: int = 0,
        /,
    ) -> tuple[DocumentObject, ...]:
        """
        Return objects linked to 'obj'

        Args:
            options: 1: recursive, 2: check link array. Options can combine.
            maxCount: to limit the number of links returned.
        """
        ...

    def supportedTypes(self) -> list[str]:
        """
        A list of supported types of objects
        """
        ...

    def getTempFileName(self, name: str, /) -> str:
        """
        Returns a unique file name, based on the given name, with a path in the temp directory of
        the document.
        """
        ...

    def getDependentDocuments(self, sort: bool = True, /) -> list[Document]:
        """
        Returns a list of documents that this document directly or indirectly links to including itself.

        Args:
            sort: whether to topologically sort the return list
        """
        ...

    def getBookedTransactionID(self) -> int:
        """
        getBookedTransactionID() -> int

        Returns the currently booked transaction id, which is the id of the current transaction OR the id
        the next transaction will stick to if no change has occurred yet
        """
        ...

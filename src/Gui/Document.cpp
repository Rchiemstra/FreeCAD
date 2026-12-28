/***************************************************************************
 *   Copyright (c) 2004 Jürgen Riegel <juergen.riegel@web.de>              *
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

#include <algorithm>
#include <cstdint>
#include <functional>
#include <initializer_list>
#include <tuple>
#include <memory>
#include <optional>
#include <list>
#include <ranges>
#include <string>
#include <map>
#include <set>
#include <unordered_map>
#include <utility>
#include <vector>
#include <cctype>
#include <exception>
#include <mutex>
#include <stdexcept>
#include <QApplication>
#include <QMdiSubWindow>
#include <QPointer>
#include <QCoreApplication>
#include <QBuffer>
#include <QCheckBox>
#include <QDir>
#include <QFileInfo>
#include <QMessageBox>
#include <QOpenGLWidget>
#include <QTextStream>
#include <QStatusBar>
#include <QThread>
#include <QTimer>
#include <Inventor/actions/SoSearchAction.h>
#include <Inventor/SoDB.h>
#include <Inventor/SoInput.h>
#include <Inventor/SoRenderManager.h>
#include <Inventor/nodes/SoBaseColor.h>
#include <Inventor/nodes/SoCamera.h>
#include <Inventor/nodes/SoCoordinate3.h>
#include <Inventor/nodes/SoDrawStyle.h>
#include <Inventor/nodes/SoGroup.h>
#include <Inventor/nodes/SoLineSet.h>
#include <Inventor/nodes/SoMaterial.h>
#include <Inventor/nodes/SoOrthographicCamera.h>
#include <Inventor/nodes/SoPerspectiveCamera.h>
#include <Inventor/nodes/SoSeparator.h>

#include <App/AutoTransaction.h>
#include <App/Document.h>
#include <App/DocumentHandle.h>
#include <App/DocumentCollaborationService.h>
#include <App/DocumentLifetimeSnapshot.h>
#include <App/DocumentWouldBlock.h>
#include <App/DocumentObject.h>
#include <App/DocumentObjectGroup.h>
#include <App/DocumentExecutionLane.h>
#include <App/GeoFeature.h>
#include <App/PropertyStandard.h>
#include <App/Transactions.h>
#include <App/ElementNamingUtils.h>
#include <App/MutationClassification.h>
#include <App/MainThreadSignal.h>
#include <Base/Console.h>
#include <Base/Exception.h>
#include <Base/Interpreter.h>
#include <Base/Matrix.h>
#include <Base/Reader.h>
#include <Base/Writer.h>
#include <Base/Tools.h>

#include "Document.h"
#include "DocumentPy.h"
#include "Application.h"
#include "Command.h"
#include "DocumentExecutionIngress.h"
#include <App/DocumentPresentationBoundary.h>
#include "Control.h"
#include "FileDialog.h"
#include "MainWindow.h"
#include "MDIView.h"
#include "NotificationArea.h"
#include "Selection.h"
#include "Thumbnail.h"
#include "Tree.h"
#include "Utilities.h"
#include "View3DInventor.h"
#include "View3DInventorViewer.h"
#include "DocumentPresentationCache.h"
#include "PresentationApplyScheduler.h"
#include "PresentationDelta.h"
#include "ViewProvider.h"
#include "ViewProviderDocumentObject.h"
#include "ViewProviderPresentationCapability.h"
#include "GuiPythonGate.h"
#include <App/DocumentRevisionIndex.h>
#include "ViewProviderDocumentObjectGroup.h"
#include "WaitCursor.h"
#include "WindowLayout.h"


FC_LOG_LEVEL_INIT("Gui", true, true)

using namespace Gui;
namespace sp = std::placeholders;

namespace Gui
{

// Pimpl class
struct DocumentP
{
    CollaborationCompatibilityAdapter collaborationCompatibilityAdapter;
    SharedPresentationCoordinator sharedPresentationCoordinator;
    mutable SharedPresentationRevisionIndex sharedPresentationRevisions;
    mutable std::optional<SharedPresentationPersistenceCapture> pendingPresentationSave;
    DocumentPresentationCache presentationCache;
    std::unique_ptr<PresentationApplyScheduler> presentationApplyScheduler;
    /** Keep committed Coin visible after apply until idle live updateData. */
    bool _preferCommittedPresentation {false};
    bool _committedPresentationInstalled {false};
    bool _committedPresentationHandoffQueued {false};
    std::uint64_t _committedPresentationHandoffGeneration {0};
    App::DocumentLifecycleEpoch _committedPresentationHandoffEpoch {0};
    bool _livePresentationCatchUpQueued {false};
    /** Providers whose show()/hide() was deferred; compared, never dereferenced. */
    std::set<const ViewProviderDocumentObject*> _deferredVisibilitySync;
    PersonalViewContextStore personalViewContexts;
    bool sharedPresentationCommitActive {false};
    bool sharedPresentationPublicationSuppressed {false};
    Thumbnail thumb;
    int _iWinCount;
    int _iDocId;
    bool _isClosing;
    bool _isModified;
    bool _isTransacting;
    bool groupedUndoRedo {true};
    /** Which close to re-issue when the in-flight lane Save reaches a terminal state. */
    Document::PendingLaneCloseKind _pendingLaneClose {Document::PendingLaneCloseKind::None};
    /** canClose() skips the save prompt once. */
    bool _suppressSavePrompt {false};
    /** closeAllDocuments() skips the save prompt for this document. */
    bool _skipSaveOnClose {false};
    std::shared_ptr<UndoRedoCompletionAnchor> undoRedoCompletionAnchor;
    bool _isActive;
    bool _restoredGuiDocument;
    bool _changeViewTouchDocument;
    bool _editWantsRestore;
    bool _editWantsRestorePrevious;
    int _editMode;
    int _editModePrevious;
    ViewProvider* _editViewProvider;
    ViewProvider* _editViewProviderPrevious;
    App::DocumentObject* _editingObject;
    ViewProviderDocumentObject* _editViewProviderParent;
    std::string _editSubname;
    std::string _editSubElement;
    std::string _workbenchName;  // Name of the workbench acting on this document
    // Updated only after onRelabel() completes.  A durable Save As outcome can
    // therefore repair core views if a throwing raw relabel observer starved
    // Gui::Application's legacy relabel path.
    std::string appliedIdentityFileName;
    std::string appliedIdentityLabel;
    // External-change signature the user declined to reload, so polling does
    // not keep prompting for the same bytes on disk.
    std::string acknowledgedExternalFileChange;
    Base::Matrix4D _editingTransform;
    View3DInventorViewer* _editingViewer;
    std::set<const App::DocumentObject*> _editObjs;

    Application* _pcAppWnd;
    // the doc/Document
    App::Document* _pcDocument;
    /// List of all registered views
    std::list<Gui::BaseView*> baseViews;
    /// List of all registered views
    std::list<Gui::BaseView*> passiveViews;
    std::map<const App::DocumentObject*, ViewProviderDocumentObject*> _ViewProviderMap;
    std::map<SoSeparator*, ViewProviderDocumentObject*> _CoinMap;
    std::map<std::string, ViewProvider*> _ViewProviderMapAnnotation;
    std::list<ViewProviderDocumentObject*> _redoViewProviders;

    using Connection = fastsignals::connection;
    using AdvancedConnection = fastsignals::advanced_connection;
    Connection connectNewObject;
    Connection connectDelObject;
    Connection connectCngObject;
    Connection connectChangedViewObject;
    Connection connectFileChangeState;
    Connection connectSaveOutcome;
    Connection connectRenObject;
    AdvancedConnection connectActObject;
    Connection connectSaveDocument;
    Connection connectRestDocument;
    Connection connectStartLoadDocument;
    Connection connectFinishLoadDocument;
    Connection connectShowHidden;

    Connection connectFinishRestoreObject;
    Connection connectExportObjects;
    Connection connectImportObjects;
    Connection connectFinishImportObjects;
    Connection connectUndoDocument;
    Connection connectRedoDocument;
    Connection connectRecomputed;
    Connection connectBecameStable;
    Connection connectSkipRecompute;
    Connection connectTransactionAppend;
    Connection connectTransactionRemove;
    Connection connectTouchedObject;
    Connection connectChangePropertyEditor;
    AdvancedConnection connectChangeDocument;

    using ConnectionBlock = fastsignals::shared_connection_block;
    ConnectionBlock connectActObjectBlocker;
    ConnectionBlock connectChangeDocumentBlocker;

    static ViewProviderDocumentObject* throwIfCastFails(ViewProvider* p)
    {
        if (auto vp = freecad_cast<ViewProviderDocumentObject*>(p)) {
            return vp;
        }

        throw Base::RuntimeError("cannot edit non ViewProviderDocumentObject");
    }

    static App::DocumentObject* tryGetObject(ViewProviderDocumentObject* vp)
    {
        auto obj = vp->getObject();
        if (!obj->isAttachedToDocument()) {
            throw Base::RuntimeError("cannot edit detached object");
        }

        return obj;
    }

    void throwIfNotInMap(App::DocumentObject* obj, App::Document* doc) const
    {
        if (_ViewProviderMap.find(obj) == _ViewProviderMap.end()) {
            // We can actually support editing external object, by calling
            // View3DInventViewer::setupEditingRoot() before exiting from
            // ViewProvider::setEditViewer(), which transfer all child node of the view
            // provider into an editing node inside the viewer of this document. And
            // that's may actually be the case, as the subname referenced sub object
            // is allowed to be in other documents.
            //
            // We just disabling editing external parent object here, for bug
            // tracking purpose. Because, bringing an unrelated external object to
            // the current view for editing will confuse user, and is certainly a
            // bug. By right, the top parent object should always belong to the
            // editing document, and the actually editing sub object can be
            // external.
            //
            // So, you can either call setEdit() with subname set to 0, which cause
            // the code above to auto detect selection context, and dispatch the
            // editing call to the correct document. Or, supply subname yourself,
            // and make sure you get the document right.
            //
            std::stringstream str;
            str << "cannot edit object '" << obj->getNameInDocument() << "': not found in document "
                << "'" << doc->getName() << "'";
            throw Base::RuntimeError(str.str());
        }
    }

    App::DocumentObject* tryGetSubObject(App::DocumentObject* obj, const char* subname)
    {
        _editingTransform = Base::Matrix4D();
        auto sobj = obj->getSubObject(subname, nullptr, &_editingTransform);
        if (!sobj || !sobj->isAttachedToDocument()) {
            std::stringstream str;
            str << "Invalid sub object '" << obj->getFullName() << '.' << (subname ? subname : "")
                << "'";
            throw Base::RuntimeError(str.str());
        }

        return sobj;
    }

    ViewProviderDocumentObject* tryGetSubViewProvider(
        ViewProviderDocumentObject* vp,
        App::DocumentObject* obj,
        App::DocumentObject* sobj
    ) const
    {
        auto svp = vp;
        if (sobj != obj) {
            svp = freecad_cast<ViewProviderDocumentObject*>(
                Application::Instance->getViewProvider(sobj)
            );
            if (!svp) {
                std::stringstream str;
                str << "Cannot edit '" << sobj->getFullName() << "' without view provider";
                throw Base::RuntimeError(str.str());
            }
        }

        return svp;
    }

    void setParentViewProvider(ViewProviderDocumentObject* vp)
    {
        _editViewProviderParent = vp;
    }

    void clearSubElement()
    {
        _editSubElement.clear();
        _editSubname.clear();
    }

    void findElementName(const char* subname)
    {
        if (subname) {
            const char* element = Data::findElementName(subname);
            if (element) {
                _editSubname = std::string(subname, element - subname);
                _editSubElement = element;
            }
            else {
                _editSubname = subname;
            }
        }
    }

    void findSubObjectList(App::DocumentObject* obj, const char* subname)
    {
        auto sobjs = obj->getSubObjectList(subname);
        _editObjs.clear();
        _editObjs.insert(sobjs.begin(), sobjs.end());
    }

    void resetFailedEditing()
    {
        _editViewProvider = nullptr;
        _editViewProviderParent = nullptr;
        _editObjs.clear();
        _editingObject = nullptr;
    }

    bool tryStartEditing(
        ViewProviderDocumentObject* vp,
        App::DocumentObject* obj,
        const char* subname,
        int ModNum
    )
    {
        auto sobj = tryGetSubObject(obj, subname);
        auto svp = tryGetSubViewProvider(vp, obj, sobj);

        setParentViewProvider(vp);
        clearSubElement();
        findElementName(subname);
        findSubObjectList(obj, subname);
        return tryStartEditing(svp, sobj, ModNum);
    }

    bool tryStartEditing(ViewProviderDocumentObject* svp, App::DocumentObject* sobj, int ModNum)
    {
        try {
            return startEditing(svp, sobj, ModNum);
        }
        catch (const Base::Exception& e) {
            resetFailedEditing();
            FC_ERR("startEditing:" << e.what());
            return false;
        }
        catch (const std::exception& e) {
            resetFailedEditing();
            FC_ERR("startEditing:" << e.what());
            return false;
        }
        catch (...) {
            resetFailedEditing();
            FC_ERR("startEditing: Unknown C++ exception");
            return false;
        }
    }

    bool startEditing(ViewProviderDocumentObject* svp, App::DocumentObject* sobj, int ModNum)
    {
        _editingObject = sobj;
        _editMode = ModNum;
        _editViewProvider = svp;  // Used to resolve start editing (find the document in edit from
                                  // within the viewprovider)
        _editViewProvider = svp->startEditing(ModNum);
        if (!_editViewProvider) {
            resetFailedEditing();
            FC_LOG("object '" << sobj->getFullName() << "' refuse to edit");
            return false;
        }

        return true;
    }

    void setEditingViewerIfPossible(View3DInventor* view3d, int ModNum)
    {
        if (view3d) {
            view3d->getViewer()->setEditingViewProvider(_editViewProvider, ModNum);
            _editingViewer = view3d->getViewer();
        }
    }

    void signalEditMode()
    {
        if (auto vpd = freecad_cast<ViewProviderDocumentObject*>(_editViewProvider)) {
            vpd->getDocument()->signalInEdit(*vpd);
        }
    }

    void setDocumentNameOfTaskDialog(App::Document* doc)
    {
        Gui::TaskView::TaskDialog* dlg = Gui::Control().activeDialog(_pcDocument);
        if (dlg) {
            dlg->setDocumentName(doc->getName());
        }
    }
};

class ParentFinder
{
public:
    ParentFinder(App::DocumentObject* obj, ViewProviderDocumentObject* vp, const std::string& subname)
        : obj {obj}
        , vp {vp}
        , subname {subname}
    {}

    App::DocumentObject* getObject() const
    {
        return obj;
    }

    ViewProviderDocumentObject* getViewProvider() const
    {
        return vp;
    }

    std::string getSubname() const
    {
        return subname;
    }

    bool findParent()
    {
        auto result = findParentAndSubName(obj);
        App::DocumentObject* parentObj = std::get<0>(result);

        if (parentObj) {
            subname = std::get<1>(result);
            obj = parentObj;
            vp = findParentObject(parentObj, subname.c_str());
            return true;
        }

        return false;
    }

private:
    static std::tuple<App::DocumentObject*, std::string> findParentAndSubName(App::DocumentObject* obj)
    {
        // No subname reference is given, we try to extract one from the current
        // selection in order to obtain the correct transformation matrix below
        auto sels = Gui::Selection().getCompleteSelection(ResolveMode::NoResolve);
        App::DocumentObject* parentObj = nullptr;
        std::string _subname;
        for (auto& sel : sels) {
            if (!sel.pObject || !sel.pObject->isAttachedToDocument()) {
                continue;
            }
            if (!parentObj) {
                parentObj = sel.pObject;
            }
            else if (parentObj != sel.pObject) {
                FC_LOG("Cannot deduce subname for editing, more than one parent?");
                parentObj = nullptr;
                break;
            }

            auto sobj = parentObj->getSubObject(sel.SubName);
            if (!sobj || (sobj != obj && sobj->getLinkedObject(true) != obj)) {
                FC_LOG("Cannot deduce subname for editing, subname mismatch");
                parentObj = nullptr;
                break;
            }

            _subname = sel.SubName;
        }

        return std::make_tuple(parentObj, _subname);
    }

    static Gui::ViewProviderDocumentObject* findParentObject(
        App::DocumentObject* parentObj,
        const char* subname
    )
    {
        FC_LOG("deduced editing reference " << parentObj->getFullName() << '.' << subname);
        auto vp = freecad_cast<ViewProviderDocumentObject*>(
            Application::Instance->getViewProvider(parentObj)
        );
        if (!vp || !vp->getDocument()) {
            throw Base::RuntimeError("invalid view provider for parent object");
        }

        return vp;
    }

private:
    App::DocumentObject* obj;
    ViewProviderDocumentObject* vp;
    std::string subname;
};

}  // namespace Gui

/* TRANSLATOR Gui::Document */

/// @namespace Gui @class Document

int Document::_iDocCount = 0;

Document::Document(App::Document* pcDocument, Application* app)
{
    d = new DocumentP;
    d->_iWinCount = 1;
    // new instance
    d->_iDocId = (++_iDocCount);
    d->_isClosing = false;
    d->_isModified = false;
    d->_isTransacting = false;
    d->_isActive = false;
    d->_restoredGuiDocument = false;
    d->_pcAppWnd = app;
    d->_pcDocument = pcDocument;
    d->appliedIdentityFileName = pcDocument->FileName.getStrValue();
    d->appliedIdentityLabel = pcDocument->Label.getStrValue();
    d->_editViewProvider = nullptr;
    d->_editViewProviderPrevious = nullptr;
    d->_editingObject = nullptr;
    d->_editViewProviderParent = nullptr;
    d->_editingViewer = nullptr;
    d->_editMode = 0;
    d->_editModePrevious = 0;
    d->_editWantsRestore = false;
    d->_editWantsRestorePrevious = false;

    d->collaborationCompatibilityAdapter.bindOwnerThreadPredicate([this]() {
        return d->_pcDocument && d->_pcDocument->isCollaborationOwnerThread();
    });

    const auto collaborationIdentity = pcDocument->collaborationIdentity();
    d->sharedPresentationRevisions.bindDocumentIdentity(
        collaborationIdentity.instanceId, collaborationIdentity.lifecycleEpoch);
    d->presentationCache.bindDocumentIdentity(
        collaborationIdentity.instanceId, collaborationIdentity.lifecycleEpoch);
    d->presentationApplyScheduler =
        std::make_unique<PresentationApplyScheduler>(d->presentationCache);

    // NOLINTBEGIN
    //  Setup the connections
    d->connectNewObject = pcDocument->signalNewObject.connect(
        std::bind(&Gui::Document::slotNewObject, this, sp::_1)
    );
    d->connectDelObject = pcDocument->signalDeletedObject.connect(
        std::bind(&Gui::Document::slotDeletedObject, this, sp::_1)
    );
    d->connectCngObject = pcDocument->signalChangedObject.connect(
        std::bind(&Gui::Document::slotChangedObject, this, sp::_1, sp::_2)
    );
    d->connectChangedViewObject = app->signalChangedObject.connect(
        std::bind(&Gui::Document::slotChangedViewObject, this, sp::_1, sp::_2)
    );
    d->connectFileChangeState = pcDocument->signalFileChangeStateChanged().connect(
        std::bind(&Gui::Document::slotFileChangeStateChanged, this, sp::_1)
    );
    d->connectSaveOutcome = pcDocument->signalSaveOutcome().connect(
        std::bind(&Gui::Document::slotSaveOutcome, this, sp::_1, sp::_2)
    );
    d->connectRenObject = pcDocument->signalRelabelObject.connect(
        std::bind(&Gui::Document::slotRelabelObject, this, sp::_1)
    );
    d->connectActObject = pcDocument->signalActivatedObject.connect(
        std::bind(&Gui::Document::slotActivatedObject, this, sp::_1),
        fastsignals::advanced_tag()
    );
    d->connectActObjectBlocker = fastsignals::shared_connection_block(d->connectActObject, false);
    d->connectSaveDocument = pcDocument->signalSaveDocument.connect(
        std::bind(&Gui::Document::Save, this, sp::_1)
    );
    d->connectRestDocument = pcDocument->signalRestoreDocument.connect(
        std::bind(&Gui::Document::Restore, this, sp::_1)
    );
    d->connectStartLoadDocument = App::GetApplication().signalStartRestoreDocument.connect(
        std::bind(&Gui::Document::slotStartRestoreDocument, this, sp::_1)
    );
    d->connectFinishLoadDocument = App::GetApplication().signalFinishRestoreDocument.connect(
        std::bind(&Gui::Document::slotFinishRestoreDocument, this, sp::_1)
    );

    d->connectShowHidden = App::GetApplication().signalShowHidden.connect(
        std::bind(&Gui::Document::slotShowHidden, this, sp::_1)
    );

    d->connectChangePropertyEditor = pcDocument->signalChangePropertyEditor.connect(
        std::bind(&Gui::Document::slotChangePropertyEditor, this, sp::_1, sp::_2)
    );
    d->connectChangeDocument
        = d->_pcDocument->signalChanged.connect  // use the same slot function
          (std::bind(&Gui::Document::slotChangePropertyEditor, this, sp::_1, sp::_2),
           fastsignals::advanced_tag());
    d->connectChangeDocumentBlocker
        = fastsignals::shared_connection_block(d->connectChangeDocument, true);
    d->connectFinishRestoreObject = pcDocument->signalFinishRestoreObject.connect(
        std::bind(&Gui::Document::slotFinishRestoreObject, this, sp::_1)
    );
    d->connectExportObjects = pcDocument->signalExportViewObjects.connect(
        std::bind(&Gui::Document::exportObjects, this, sp::_1, sp::_2)
    );
    d->connectImportObjects = pcDocument->signalImportViewObjects.connect(
        std::bind(&Gui::Document::importObjects, this, sp::_1, sp::_2, sp::_3)
    );
    d->connectFinishImportObjects = pcDocument->signalFinishImportObjects.connect(
        std::bind(&Gui::Document::slotFinishImportObjects, this, sp::_1)
    );

    d->connectUndoDocument = pcDocument->signalUndo.connect(
        std::bind(&Gui::Document::slotUndoDocument, this, sp::_1)
    );
    d->connectRedoDocument = pcDocument->signalRedo.connect(
        std::bind(&Gui::Document::slotRedoDocument, this, sp::_1)
    );
    d->connectRecomputed = pcDocument->signalRecomputed.connect(
        std::bind(&Gui::Document::slotRecomputed, this, sp::_1)
    );
    d->connectBecameStable = pcDocument->signalBecameStable.connect(
        std::bind(&Gui::Document::slotBecameStable, this, sp::_1)
    );
    d->connectSkipRecompute = pcDocument->signalSkipRecompute.connect(
        std::bind(&Gui::Document::slotSkipRecompute, this, sp::_1, sp::_2)
    );
    d->connectTouchedObject = pcDocument->signalTouchedObject.connect(
        std::bind(&Gui::Document::slotTouchedObject, this, sp::_1)
    );

    d->connectTransactionAppend = pcDocument->signalTransactionAppend.connect(
        std::bind(&Gui::Document::slotTransactionAppend, this, sp::_1, sp::_2)
    );
    d->connectTransactionRemove = pcDocument->signalTransactionRemove.connect(
        std::bind(&Gui::Document::slotTransactionRemove, this, sp::_1, sp::_2)
    );
    // NOLINTEND

    // pointer to the python class
    // NOTE: As this Python object doesn't get returned to the interpreter we
    // mustn't increment it (Werner Jan-12-2006)
    Base::PyGILStateLocker lock;
    _pcDocPy = new Gui::DocumentPy(this);

    ParameterGrp::handle hGrp = App::GetApplication().GetParameterGroupByPath(
        "User parameter:BaseApp/Preferences/Document"
    );

    d->_pcDocument->setMaxUndoStackSize(hGrp->GetInt("MaxUndoSize", 20));
    d->_changeViewTouchDocument = hGrp->GetBool("ChangeViewProviderTouchDocument", true);
}

Document::~Document()
{
    if (d->undoRedoCompletionAnchor) {
        d->undoRedoCompletionAnchor->active.store(false, std::memory_order_release);
    }

    // disconnect everything to avoid to be double-deleted
    // in case an exception is raised somewhere
    d->connectNewObject.disconnect();
    d->connectDelObject.disconnect();
    d->connectCngObject.disconnect();
    d->connectFileChangeState.disconnect();
    d->connectSaveOutcome.disconnect();
    d->connectChangedViewObject.disconnect();
    d->connectRenObject.disconnect();
    d->connectActObject.disconnect();
    d->connectSaveDocument.disconnect();
    d->connectRestDocument.disconnect();
    d->connectStartLoadDocument.disconnect();
    d->connectFinishLoadDocument.disconnect();

    d->connectShowHidden.disconnect();
    d->connectFinishRestoreObject.disconnect();
    d->connectExportObjects.disconnect();
    d->connectImportObjects.disconnect();
    d->connectFinishImportObjects.disconnect();
    d->connectUndoDocument.disconnect();
    d->connectRedoDocument.disconnect();
    d->connectRecomputed.disconnect();
    d->connectBecameStable.disconnect();
    d->connectSkipRecompute.disconnect();
    d->connectTransactionAppend.disconnect();
    d->connectTransactionRemove.disconnect();
    d->connectTouchedObject.disconnect();
    d->connectChangePropertyEditor.disconnect();
    d->connectChangeDocument.disconnect();

    // e.g. if document gets closed from within a Python command
    d->_isClosing = true;
    d->_preferCommittedPresentation = false;
    syncCommittedPresentationInViewers();
    // calls Document::detachView() and alter the view list
    std::list<Gui::BaseView*> temp = d->baseViews;
    for (auto& it : temp) {
        it->deleteSelf();
    }

    for (const auto& vp : d->_ViewProviderMap) {
        delete vp.second;
    }

    for (const auto& va : d->_ViewProviderMapAnnotation) {
        delete va.second;
    }

    // remove the reference from the object
    Base::PyGILStateLocker lock;
    _pcDocPy->setInvalid();
    _pcDocPy->DecRef();
    delete d;
}

//*****************************************************************************************************
// 3D viewer handling
//*****************************************************************************************************

bool Document::setEdit(Gui::ViewProvider* p, int ModNum, const char* subname)
{
    try {
        return trySetEdit(p, ModNum, subname);
    }
    catch (const Base::Exception& e) {
        FC_ERR("setEdit:" << e.what());
        return false;
    }
    catch (const std::exception& e) {
        FC_ERR("setEdit:" << e.what());
        return false;
    }
    catch (...) {
        FC_ERR("setEdit: Unknown C++ exception");
        return false;
    }
}

void Document::resetIfEditing()
{
    // Fix regression: https://forum.freecad.org/viewtopic.php?f=19&t=43629&p=371972#p371972
    // When an object is already in edit mode a subsequent call for editing is only possible
    // when resetting the currently edited object.
    if (d->_editViewProvider) {
        _resetEdit();
    }
}

View3DInventor* Document::openEditingView3D(const ViewProviderDocumentObject* vp)
{
    auto view3d = dynamic_cast<View3DInventor*>(getActiveView());
    // if the currently active view is not the 3d view search for it and activate it
    if (view3d) {
        getMainWindow()->setActiveWindow(view3d);
    }
    else {
        view3d = dynamic_cast<View3DInventor*>(setActiveView(vp));
    }

    return view3d;
}

View3DInventor* Document::openEditingView3D(const App::DocumentObject* obj)
{
    if (auto vp
        = freecad_cast<ViewProviderDocumentObject*>(Application::Instance->getViewProvider(obj))) {
        return openEditingView3D(vp);
    }

    return nullptr;
}

bool Document::trySetEdit(Gui::ViewProvider* p, int ModNum, const char* subname)
{
    auto vp = DocumentP::throwIfCastFails(p);

    auto obj = DocumentP::tryGetObject(vp);

    std::string _subname = subname ? subname : "";
    if (_subname.empty()) {
        ParentFinder finder(obj, vp, _subname);
        if (finder.findParent()) {
            _subname = finder.getSubname();
            obj = finder.getObject();
            vp = finder.getViewProvider();
            if (vp->getDocument() != this) {
                resetIfEditing();

                return vp->getDocument()->setEdit(vp, ModNum, _subname.c_str());
            }
        }
    }

    // Fix for #13852: When switching edit directly between sketches, resetIfEditing()
    // triggers unsetEdit() on the previous sketch which restores its selection.
    // This clobbers the selection of the new sketch that ParentFinder relies on.
    // Moving resetIfEditing() after ParentFinder ensures we resolve the parent context correctly
    // using the current selection before closing the previous edit.
    resetIfEditing();

    d->throwIfNotInMap(obj, getDocument());

    Application::Instance->setEditDocument(this);

    if (!d->tryStartEditing(vp, obj, _subname.c_str(), ModNum)) {
        d->setDocumentNameOfTaskDialog(getDocument());
        return false;
    }

    d->setDocumentNameOfTaskDialog(getDocument());

    auto view3d = openEditingView3D(vp);
    d->setEditingViewerIfPossible(view3d, ModNum);
    d->signalEditMode();

    return true;
}

const Base::Matrix4D& Document::getEditingTransform() const
{
    return d->_editingTransform;
}

void Document::setEditingTransform(const Base::Matrix4D& mat)
{
    d->_editObjs.clear();
    d->_editingTransform = mat;
    auto activeView = dynamic_cast<View3DInventor*>(getActiveView());
    if (activeView) {
        activeView->getViewer()->setEditingTransform(mat);
    }
}

void Document::resetEdit()
{
    bool vpIsNotNull = d->_editViewProvider != nullptr;
    bool vpHasChanged = d->_editViewProvider != d->_editViewProviderPrevious;
    int modeToRestore = d->_editModePrevious;
    Gui::ViewProvider* vpToRestore = d->_editViewProviderPrevious;
    bool shouldRestorePrevious = d->_editWantsRestorePrevious;

    Application::Instance->unsetEditDocument(this);

    if (vpIsNotNull && vpHasChanged && shouldRestorePrevious) {
        setEdit(vpToRestore, modeToRestore);
    }
}

void Document::_resetEdit()
{
    if (d->_editViewProvider) {
        for (auto* v : d->baseViews) {
            auto activeView = dynamic_cast<View3DInventor*>(v);
            if (activeView) {
                activeView->getViewer()->resetEditingViewProvider();
            }
        }

        d->_editViewProvider->finishEditing();

        d->_editViewProviderPrevious = d->_editViewProvider;
        d->_editModePrevious = d->_editMode;
        d->_editWantsRestorePrevious = d->_editWantsRestore;
        d->_editWantsRestore = false;

        // Have to check d->_editViewProvider below, because there is a chance
        // the editing object gets deleted inside the above call to
        // 'finishEditing()', which will trigger our slotDeletedObject(), which
        // nullifies _editViewProvider.
        if (d->_editViewProvider
            && d->_editViewProvider->isDerivedFrom<ViewProviderDocumentObject>()) {
            auto vpd = static_cast<ViewProviderDocumentObject*>(d->_editViewProvider);
            vpd->getDocument()->signalResetEdit(*vpd);
        }
        d->_editViewProvider = nullptr;

        // The logic below is not necessary anymore, because this method is
        // changed into a private one,  _resetEdit(). And the exposed
        // resetEdit() above calls into Application->unsetEditDocument() which
        // will prevent recursive calling.

        App::GetApplication().commitTransaction(getDocument()->getBookedTransactionID());
    }
    d->_editViewProviderParent = nullptr;
    d->_editingViewer = nullptr;
    d->_editObjs.clear();
    d->_editingObject = nullptr;
    Application::Instance->unsetEditDocument(this);
}

ViewProvider* Document::getInEdit(
    ViewProviderDocumentObject** parentVp,
    std::string* subname,
    int* mode,
    std::string* subelement
) const
{
    if (parentVp) {
        *parentVp = d->_editViewProviderParent;
    }
    if (subname) {
        *subname = d->_editSubname;
    }
    if (subelement) {
        *subelement = d->_editSubElement;
    }
    if (mode) {
        *mode = d->_editMode;
    }

    if (d->_editViewProvider) {
        // there is only one 3d view which is in edit mode
        auto activeView = dynamic_cast<View3DInventor*>(getActiveView());
        if (activeView && activeView->getViewer()->isEditingViewProvider()) {
            return d->_editViewProvider;
        }
    }

    return nullptr;
}
ViewProvider* Document::getEditViewProvider() const
{
    return d->_editViewProvider;
}

void Document::setInEdit(ViewProviderDocumentObject* parentVp, const char* subname)
{
    if (d->_editViewProvider) {
        d->_editViewProviderParent = parentVp;
        d->_editSubname = subname ? subname : "";
    }
}

void Document::setAnnotationViewProvider(const char* name, ViewProvider* pcProvider)
{
    if (Application::Instance) {
        Application::Instance->ensureSharedPresentationStructureMutationAllowed();
    }
    // already in ?
    std::map<std::string, ViewProvider*>::iterator it = d->_ViewProviderMapAnnotation.find(name);
    if (it != d->_ViewProviderMapAnnotation.end()) {
        removeAnnotationViewProvider(name);
    }

    // add
    d->_ViewProviderMapAnnotation[name] = pcProvider;

    // cycling to all views of the document
    for (auto* v : d->baseViews) {
        auto activeView = dynamic_cast<View3DInventor*>(v);
        if (activeView) {
            activeView->getViewer()->addViewProvider(pcProvider);
        }
    }
}

void Document::setEditRestore(bool askRestore)
{
    d->_editWantsRestore = askRestore;
}

ViewProvider* Document::getAnnotationViewProvider(const char* name) const
{
    std::map<std::string, ViewProvider*>::const_iterator it = d->_ViewProviderMapAnnotation.find(name);
    return ((it != d->_ViewProviderMapAnnotation.end()) ? it->second : 0);
}

bool Document::isAnnotationViewProvider(const ViewProvider* vp) const
{
    for (const auto& va : d->_ViewProviderMapAnnotation) {
        if (va.second == vp) {
            return true;
        }
    }
    return false;
}


ViewProvider* Document::takeAnnotationViewProvider(const char* name)
{
    if (Application::Instance) {
        Application::Instance->ensureSharedPresentationStructureMutationAllowed();
    }
    auto it = d->_ViewProviderMapAnnotation.find(name);
    if (it == d->_ViewProviderMapAnnotation.end()) {
        return nullptr;
    }

    ViewProvider* vp = it->second;
    d->_ViewProviderMapAnnotation.erase(it);

    // cycling to all views of the document
    for (auto vIt : d->baseViews) {
        if (auto activeView = dynamic_cast<View3DInventor*>(vIt)) {
            activeView->getViewer()->removeViewProvider(vp);
        }
    }

    return vp;
}


void Document::removeAnnotationViewProvider(const char* name)
{
    delete takeAnnotationViewProvider(name);
}


ViewProvider* Document::getViewProvider(const App::DocumentObject* Feat) const
{
    std::map<const App::DocumentObject*, ViewProviderDocumentObject*>::const_iterator it
        = d->_ViewProviderMap.find(Feat);
    return ((it != d->_ViewProviderMap.end()) ? it->second : 0);
}

std::vector<ViewProvider*> Document::getViewProvidersOfType(const Base::Type& typeId) const
{
    std::vector<ViewProvider*> Objects;
    for (const auto& vp : d->_ViewProviderMap) {
        if (vp.second->isDerivedFrom(typeId)) {
            Objects.push_back(vp.second);
        }
    }
    return Objects;
}

ViewProvider* Document::getViewProviderByName(const char* name) const
{
    // first check on feature name
    App::DocumentObject* pcFeat = getDocument()->getObject(name);

    if (pcFeat) {
        std::map<const App::DocumentObject*, ViewProviderDocumentObject*>::const_iterator it
            = d->_ViewProviderMap.find(pcFeat);

        if (it != d->_ViewProviderMap.end()) {
            return it->second;
        }
    }
    else {
        // then try annotation name
        std::map<std::string, ViewProvider*>::const_iterator it2
            = d->_ViewProviderMapAnnotation.find(name);

        if (it2 != d->_ViewProviderMapAnnotation.end()) {
            return it2->second;
        }
    }

    return nullptr;
}

bool Document::isShow(const char* name)
{
    ViewProvider* pcProv = getViewProviderByName(name);
    return pcProv ? pcProv->isShow() : false;
}

/// put the feature in show
void Document::setShow(const char* name)
{
    ViewProvider* pcProv = getViewProviderByName(name);

    if (pcProv && pcProv->isDerivedFrom<ViewProviderDocumentObject>()) {
        static_cast<ViewProviderDocumentObject*>(pcProv)->Visibility.setValue(true);
    }
}

/// set the feature in Noshow
void Document::setHide(const char* name)
{
    ViewProvider* pcProv = getViewProviderByName(name);

    if (pcProv && pcProv->isDerivedFrom<ViewProviderDocumentObject>()) {
        static_cast<ViewProviderDocumentObject*>(pcProv)->Visibility.setValue(false);
    }
}

/// set the feature in Noshow
void Document::setPos(const char* name, const Base::Matrix4D& rclMtrx)
{
    ViewProvider* pcProv = getViewProviderByName(name);
    if (pcProv) {
        pcProv->setTransformation(rclMtrx);
    }
}

//*****************************************************************************************************
// Document
//*****************************************************************************************************
void Document::slotNewObject(const App::DocumentObject& Obj)
{
    auto pcProvider = static_cast<ViewProviderDocumentObject*>(getViewProvider(&Obj));
    if (!pcProvider) {
        std::string_view cName {Obj.getViewProviderNameStored()};
        for (;;) {
            if (cName.empty()) {
                // handle document object with no view provider specified
                FC_LOG(Obj.getFullName() << " has no view provider specified");
                return;
            }
            Base::Type type = Base::Type::getTypeIfDerivedFrom(
                cName,
                ViewProviderDocumentObject::getClassTypeId(),
                true
            );
            pcProvider = static_cast<ViewProviderDocumentObject*>(type.createInstance());
            // createInstance could return a null pointer
            if (!pcProvider) {
                // type not derived from ViewProviderDocumentObject!!!
                FC_ERR("Invalid view provider type '" << cName << "' for " << Obj.getFullName());
                return;
            }
            else if (cName != Obj.getViewProviderName() && !pcProvider->allowOverride(Obj)) {
                FC_WARN("View provider type '" << cName << "' does not support " << Obj.getFullName());
                delete pcProvider;
                pcProvider = nullptr;
                cName = Obj.getViewProviderName();
            }
            else {
                break;
            }
        }

        d->_ViewProviderMap[&Obj] = pcProvider;
        d->_CoinMap[pcProvider->getRoot()] = pcProvider;
        pcProvider->setStatus(Gui::ViewStatus::TouchDocument, d->_changeViewTouchDocument);

        try {
            // if successfully created set the right name and calculate the view
            // FIXME: Consider to change argument of attach() to const pointer
            pcProvider->attach(const_cast<App::DocumentObject*>(&Obj));
            pcProvider->updateView();
            pcProvider->setActiveMode();
        }
        catch (const Base::MemoryException& e) {
            FC_ERR("Memory exception in " << Obj.getFullName() << " thrown: " << e.what());
        }
        catch (Base::Exception& e) {
            e.reportException();
        }
#ifndef FC_DEBUG
        catch (...) {
            FC_ERR("Unknown exception in Feature " << Obj.getFullName() << " thrown");
        }
#endif
    }
    else {
        try {
            pcProvider->reattach(const_cast<App::DocumentObject*>(&Obj));
        }
        catch (Base::Exception& e) {
            e.reportException();
        }
    }

    if (pcProvider) {
        // cycling to all views of the document
        for (auto* v : d->baseViews) {
            auto activeView = dynamic_cast<View3DInventor*>(v);
            if (activeView) {
                activeView->getViewer()->addViewProvider(pcProvider);
            }
        }

        // adding to the tree
        signalNewObject(*pcProvider);
        pcProvider->pcDocument = this;

        // it is possible that a new viewprovider already claims children
        handleChildren3D(pcProvider);
        if (d->_isTransacting) {
            d->_redoViewProviders.push_back(pcProvider);
        }
    }
}

void Document::slotDeletedObject(const App::DocumentObject& Obj)
{
    // Replay may follow same-name replacement. Compare the deleted identity,
    // never resolve its old name against the current document here.
    d->personalViewContexts.retireObjectSelection(reinterpret_cast<std::uintptr_t>(&Obj));
    // cycling to all views of the document
    ViewProvider* viewProvider = getViewProvider(&Obj);
    if (!viewProvider) {
        return;
    }

    if (d->_editViewProvider == viewProvider || d->_editViewProviderParent == viewProvider) {
        _resetEdit();
    }
    else {
        Application::Instance->unsetEditDocumentIf([&viewProvider](Gui::Document* editdoc) {
            return editdoc->d->_editViewProvider == viewProvider
                || editdoc->d->_editViewProviderParent == viewProvider;
        });
    }

    handleChildren3D(viewProvider, true);

    if (viewProvider && viewProvider->isDerivedFrom(ViewProviderDocumentObject::getClassTypeId())) {
        // go through the views
        for (auto* v : d->baseViews) {
            auto activeView = dynamic_cast<View3DInventor*>(v);
            if (activeView) {
                activeView->getViewer()->removeViewProvider(viewProvider);
            }
        }

        // removing from tree
        signalDeletedObject(*(static_cast<ViewProviderDocumentObject*>(viewProvider)));
    }

    viewProvider->beforeDelete();
}

void Document::beforeDelete()
{
    WindowLayout::save(*this, d->_pcDocument->FileName.getValue());

    Application::Instance->unsetEditDocumentIf([this](Gui::Document* editDoc) {
        auto vp = freecad_cast<ViewProviderDocumentObject*>(editDoc->d->_editViewProvider);
        auto vpp = freecad_cast<ViewProviderDocumentObject*>(editDoc->d->_editViewProviderParent);

        return editDoc == this || (vp && vp->getDocument() == this)
            || (vpp && vpp->getDocument() == this);
    });
    for (auto& v : d->_ViewProviderMap) {
        v.second->beforeDelete();
    }
}

void Document::slotChangedObject(const App::DocumentObject& Obj, const App::Property& Prop)
{
    // Replay, the stable-signal lock, a busy lane, an atomic presentation
    // admission, or a non-GUI caller must not touch Coin or getMainWindow().
    // catchUpIdleLivePresentation() runs after scheduleGuiSingleShot once
    // those are clear.
    std::optional<App::LivePresentationRefreshScope> refresh;
    if (!deferLivePresentationUpdates()) {
        refresh.emplace();
    }
    if (!refresh || !refresh->acquired()) {
        if (&Prop == &Obj.Visibility) {
            noteDeferredVisibilityChange(
                freecad_cast<ViewProviderDocumentObject*>(getViewProvider(&Obj)));
        }
        scheduleLivePresentationCatchUp();
        return;
    }

    ViewProvider* viewProvider = getViewProvider(&Obj);
    if (viewProvider) {
        if (d->_preferCommittedPresentation) {
            d->_preferCommittedPresentation = false;
            syncCommittedPresentationInViewers();
        }
        try {
            viewProvider->update(&Prop);
            if (d->_editingViewer && d->_editingObject && d->_editViewProviderParent
                && (Prop.isDerivedFrom<App::PropertyPlacement>()
                    // Issue ID 0004230 : getName() can return null in which case strstr() crashes
                    || (Prop.getName() && strstr(Prop.getName(), "Scale")))
                && d->_editObjs.contains(&Obj)) {
                Base::Matrix4D mat;
                auto sobj = d->_editViewProviderParent->getObject()
                                ->getSubObject(d->_editSubname.c_str(), nullptr, &mat);
                if (sobj == d->_editingObject && d->_editingTransform != mat) {
                    d->_editingTransform = mat;
                    d->_editingViewer->setEditingTransform(d->_editingTransform);
                }
            }
        }
        catch (const Base::MemoryException& e) {
            FC_ERR("Memory exception in " << Obj.getFullName() << " thrown: " << e.what());
        }
        catch (Base::Exception& e) {
            e.reportException();
        }
        catch (const std::exception& e) {
            FC_ERR("C++ exception in " << Obj.getFullName() << " thrown " << e.what());
        }
        catch (...) {
            FC_ERR("Cannot update representation for " << Obj.getFullName());
        }

        handleChildren3D(viewProvider);

        if (viewProvider->isDerivedFrom<ViewProviderDocumentObject>()) {
            signalChangedObject(static_cast<ViewProviderDocumentObject&>(*viewProvider), Prop);
        }
    }

    if (Application::Instance) {
        Application::Instance->updateActions(true);
    }
}

void Document::slotRelabelObject(const App::DocumentObject& Obj)
{
    ViewProvider* viewProvider = getViewProvider(&Obj);
    if (viewProvider && viewProvider->isDerivedFrom<ViewProviderDocumentObject>()) {
        signalRelabelObject(*(static_cast<ViewProviderDocumentObject*>(viewProvider)));
    }
}

void Document::slotTransactionAppend(const App::DocumentObject& obj, App::Transaction* transaction)
{
    ViewProvider* viewProvider = getViewProvider(&obj);
    if (viewProvider && viewProvider->isDerivedFrom<ViewProviderDocumentObject>()) {
        transaction->addObjectDel(viewProvider);
    }
}

void Document::slotTransactionRemove(const App::DocumentObject& obj, App::Transaction* transaction)
{
    std::map<const App::DocumentObject*, ViewProviderDocumentObject*>::const_iterator it
        = d->_ViewProviderMap.find(&obj);
    if (it != d->_ViewProviderMap.end()) {
        ViewProvider* viewProvider = it->second;

        auto itC = d->_CoinMap.find(viewProvider->getRoot());
        if (itC != d->_CoinMap.end()) {
            d->_CoinMap.erase(itC);
        }

        d->_ViewProviderMap.erase(&obj);
        // transaction being a nullptr indicates that undo/redo is off and the object
        // can be safely deleted
        if (transaction) {
            // A compatibility commit defers this signal until the document
            // object is already in the undo transaction. Restoring records in
            // sequence order must put this provider back before that object.
            transaction->addObjectNewBefore(viewProvider, &obj);
        }
        else {
            delete viewProvider;
        }
    }
}

void Document::slotActivatedObject(const App::DocumentObject& Obj)
{
    ViewProvider* viewProvider = getViewProvider(&Obj);
    if (viewProvider && viewProvider->isDerivedFrom<ViewProviderDocumentObject>()) {
        signalActivatedObject(*(static_cast<ViewProviderDocumentObject*>(viewProvider)));
    }
}

void Document::slotUndoDocument(const App::Document& doc)
{
    if (d->_pcDocument != &doc) {
        return;
    }

    signalUndoDocument(*this);
    if (auto* window = getMainWindow()) {
        window->updateActions();
    }
}

void Document::slotRedoDocument(const App::Document& doc)
{
    if (d->_pcDocument != &doc) {
        return;
    }

    signalRedoDocument(*this);
    if (auto* window = getMainWindow()) {
        window->updateActions();
    }
}

void Document::slotRecomputed(const App::Document& doc)
{
    if (d->_pcDocument != &doc) {
        return;
    }
    // Presentation capture runs on the document owner thread via the boundary hook.
    // Defer only passive GUI refresh so signal marshalling stays cheap.
    const std::string docName = doc.getName();
    const bool presentationBoundaryActive = App::hasDocumentPresentationBoundaryCallback();
    Gui::schedulePassiveGuiRefresh([docName, presentationBoundaryActive]() {
        auto* appDoc = App::GetApplication().getDocument(docName.c_str());
        if (!appDoc) {
            return;
        }
        auto* guiDoc = Application::Instance->getDocument(appDoc);
        if (!guiDoc || guiDoc->isAboutToClose()) {
            return;
        }
        if (!presentationBoundaryActive) {
            guiDoc->publishPresentationRevisionFromModel();
        }
        if (auto* window = getMainWindow()) {
            window->updateActions();
        }
        TreeWidget::updateStatus();
    });
}

namespace
{
// The queued live-presentation callbacks (the idle catch-up and the
// committed-root handoff) capture the document name, never a pointer, because
// the document may close before they run on the GUI thread. Both re-resolve it
// here. A document still in the name map is still registered for
// collaboration: Application::closeDocument() erases the map entry before it
// drops the registry entry, so collaborationIdentity() does not throw for it.
// Live model state is read only after App::LivePresentationRefreshScope
// admission, in catchUpIdleLivePresentation() and in the handoff.
App::Document* findQueuedPresentationDocument(const std::string& docName)
{
    if (!Gui::Application::Instance) {
        return nullptr;
    }
    auto* appDoc = App::GetApplication().getDocument(docName.c_str());
    return appDoc;
}
}  // namespace

void Document::slotBecameStable(const App::Document& doc)
{
    if (d->_pcDocument != &doc) {
        return;
    }

    // Stability alone does not mean that any live view data was deferred. In
    // particular, an unchanged compatibility read must not replay every App
    // property through every view provider. The actual deferred App/provider
    // paths queue their own catch-up. Keep the committed-root handoff too: a
    // busy lane can install that root without setting explicit preference.
    if (d->_livePresentationCatchUpQueued || !d->_deferredVisibilitySync.empty()
        || d->_preferCommittedPresentation) {
        // The deferred work already owns its full provider refresh.
        scheduleLivePresentationCatchUp();
        return;
    }
    const auto identity = doc.collaborationIdentity();
    if (!d->_committedPresentationInstalled
        || (d->_committedPresentationHandoffQueued
            && d->_committedPresentationHandoffEpoch == identity.lifecycleEpoch)) {
        return;
    }

    // A read may have displayed the immutable committed root while the lane
    // was busy. Only swap that sibling back to live picking; updateView() on
    // every unchanged provider is neither necessary nor cheap. Keep this
    // wake independent of the full-refresh queue so a real deferred change
    // arriving before delivery cannot be consumed by the lightweight handoff.
    d->_committedPresentationHandoffQueued = true;
    d->_committedPresentationHandoffEpoch = identity.lifecycleEpoch;
    const auto generation = ++d->_committedPresentationHandoffGeneration;
    const std::string docName = doc.getName();
    Gui::scheduleGuiSingleShot(0, [docName, identity, generation]() {
        auto* appDoc = findQueuedPresentationDocument(docName);
        if (!appDoc) {
            return;
        }
        const auto current = appDoc->collaborationIdentity();
        if (current.instanceId != identity.instanceId) {
            return;
        }
        auto* guiDoc = Application::Instance->getDocument(appDoc);
        if (!guiDoc || guiDoc->d->_committedPresentationHandoffGeneration != generation) {
            return;
        }
        // Release only this queued wake, even if the same live document has
        // advanced epoch. An older callback must never clear a newer wake.
        guiDoc->d->_committedPresentationHandoffQueued = false;
        if (guiDoc->isAboutToClose()) {
            return;
        }
        if (current.lifecycleEpoch != identity.lifecycleEpoch) {
            guiDoc->slotBecameStable(*appDoc);
            return;
        }
        if (!guiDoc->d->_committedPresentationInstalled) {
            return;
        }
        if (guiDoc->d->_livePresentationCatchUpQueued
            || !guiDoc->d->_deferredVisibilitySync.empty()
            || guiDoc->d->_preferCommittedPresentation) {
            guiDoc->scheduleLivePresentationCatchUp();
            return;
        }
        App::LivePresentationRefreshScope refresh;
        if (!refresh.acquired() || guiDoc->deferLivePresentationUpdates()) {
            guiDoc->slotBecameStable(*appDoc);
            return;
        }
        guiDoc->syncCommittedPresentationInViewers();
        for (auto* view : guiDoc->d->baseViews) {
            auto* inventorView = dynamic_cast<View3DInventor*>(view);
            if (inventorView && inventorView->getViewer()) {
                inventorView->getViewer()->redraw();
            }
        }
    });
}

bool Document::deferLivePresentationUpdates() const
{
    if (!d->_pcDocument || !App::MainThreadSignalConfig::isMainThread()) {
        return true;
    }
    // Undo/redo apply on the lane owner through dispatchToOwner(), which
    // does not mark the lane busy. Catch-up in that window writes view
    // properties over the values Paste just restored.
    return d->_pcDocument->collaborationNotificationsReplaying()
        || d->_pcDocument->collaborationStableNotificationActive()
        || documentExecutionLaneBusy(*d->_pcDocument)
        || d->_pcDocument->isPerformingTransaction()
        || App::atomicPresentationMutationAdmissionActive();
}

void Document::noteDeferredVisibilityChange(const ViewProviderDocumentObject* viewProvider)
{
    if (viewProvider) {
        d->_deferredVisibilitySync.insert(viewProvider);
    }
}

bool Document::hasDeferredVisibilityChange(
    const ViewProviderDocumentObject* viewProvider) const
{
    return d->_deferredVisibilitySync.contains(viewProvider);
}

void Document::scheduleLivePresentationCatchUp()
{
    if (!d->_pcDocument || d->_livePresentationCatchUpQueued) {
        return;
    }
    d->_livePresentationCatchUpQueued = true;
    const std::string docName = d->_pcDocument->getName();
    Gui::scheduleGuiSingleShot(0, [docName]() {
        auto* appDoc = findQueuedPresentationDocument(docName);
        if (!appDoc) {
            return;
        }
        auto* guiDoc = Application::Instance->getDocument(appDoc);
        if (!guiDoc || guiDoc->isAboutToClose()) {
            return;
        }
        // applyQueuedLivePresentation() may have done the work already.
        if (std::exchange(guiDoc->d->_livePresentationCatchUpQueued, false)) {
            guiDoc->catchUpIdleLivePresentation();
        }
    });
}

bool Document::applyQueuedLivePresentation()
{
    if (!d->_livePresentationCatchUpQueued) {
        return true;
    }
    if (deferLivePresentationUpdates()) {
        return false;
    }
    // Queues itself again when the refresh is not admitted.
    d->_livePresentationCatchUpQueued = false;
    catchUpIdleLivePresentation();
    return !d->_livePresentationCatchUpQueued;
}

void Document::catchUpIdleLivePresentation()
{
    if (isAboutToClose() || !d->_pcDocument) {
        return;
    }

    // Reserve before consulting live App state. The lane/replay checks guard
    // executing work; pending recompute need not delay idle presentation.
    App::LivePresentationRefreshScope refresh;
    if (!refresh.acquired() || deferLivePresentationUpdates()) {
        scheduleLivePresentationCatchUp();
        return;
    }

    // Live Coin was skipped while the lane was busy or notifications were
    // replaying. Drop committed preference and refresh view providers so
    // picking / materials / edit overlays match the post-recompute model.
    d->_preferCommittedPresentation = false;
    syncCommittedPresentationInViewers();

    // Only re-apply show()/hide() calls that were actually deferred; other
    // providers may hold intentional scene-only visibility (e.g. a PartDesign
    // boolean exposing its active tool body) that Visibility does not mirror.
    const auto deferredVisibility = std::exchange(d->_deferredVisibilitySync, {});
    for (auto& entry : d->_ViewProviderMap) {
        ViewProviderDocumentObject* viewProvider = entry.second;
        if (!viewProvider) {
            continue;
        }
        try {
            // Deferred slotChangedObject records the provider but skips
            // ViewProviderDocumentObject::update(), the only copy of App
            // Visibility onto the view provider. updateView() below still
            // refreshes every other App property through updateData().
            const bool deferred = deferredVisibility.contains(viewProvider);
            if (deferred) {
                if (App::DocumentObject* object = viewProvider->getObject()) {
                    viewProvider->update(&object->Visibility);
                }
            }
            const bool wantVisible = viewProvider->Visibility.getValue();
            if (deferred && wantVisible != viewProvider->isShow()) {
                if (wantVisible) {
                    viewProvider->show();
                }
                else {
                    viewProvider->hide();
                }
            }
            const bool sceneOnlyVisible = !deferred && !wantVisible && viewProvider->isShow();
            viewProvider->updateView();
            if (sceneOnlyVisible && !viewProvider->isShow()) {
                // updateView() re-applies Visibility; keep the scene-only exposure.
                viewProvider->Gui::ViewProvider::show();
            }
            handleChildren3D(viewProvider);
        }
        catch (const Base::Exception& exception) {
            exception.reportException();
        }
        catch (const std::exception& exception) {
            FC_ERR("C++ exception refreshing live presentation: " << exception.what());
        }
        catch (...) {
            FC_ERR("Cannot refresh live presentation for view provider");
        }
    }

    for (auto* view : d->baseViews) {
        auto* inventorView = dynamic_cast<View3DInventor*>(view);
        if (!inventorView) {
            continue;
        }
        if (auto* viewer = inventorView->getViewer()) {
            viewer->redraw();
        }
    }
}

// This function is called when some asks to recompute a document that is marked
// as 'SkipRecompute'. We'll check if we are the current document, and if either
// not given an explicit recomputing object list, or the given single object is
// the eidting object or the active object. If the conditions are met, we'll
// force recompute only that object and all its dependent objects.
void Document::slotSkipRecompute(const App::Document& doc, const std::vector<App::DocumentObject*>& objs)
{
    if (d->_pcDocument != &doc) {
        return;
    }
    if (objs.size() > 1 || App::GetApplication().getActiveDocument() != &doc
        || !doc.testStatus(App::Document::AllowPartialRecompute)) {
        return;
    }
    App::DocumentObject* obj = nullptr;

    if (Gui::Application::Instance->isInEdit(this)) {
        auto vp = freecad_cast<ViewProviderDocumentObject*>(getInEdit());
        if (vp) {
            obj = vp->getObject();
        }
    }
    if (objs.size() > 1 || App::GetApplication().getActiveDocument() != &doc
        || !doc.testStatus(App::Document::AllowPartialRecompute)) {
        return;
    }

    auto editDoc = Application::Instance->editDocument();
    if (editDoc) {
        auto vp = freecad_cast<ViewProviderDocumentObject*>(editDoc->getInEdit());
        if (vp) {
            obj = vp->getObject();
        }
    }
    if (!obj) {
        obj = doc.getActiveObject();
    }
    if (!obj || !obj->isAttachedToDocument() || (!objs.empty() && objs.front() != obj)) {
        return;
    }
    // Section 3: do not call recomputeFeature directly on the GUI thread.
    // Submit via the async ingress so the lane serialises it correctly.
    requestDocumentRecompute(
        *d->_pcDocument, {obj}, /*force=*/true, /*options=*/0, /*quiet=*/true);
}

void Document::slotTouchedObject(const App::DocumentObject& Obj)
{
    if (deferLivePresentationUpdates()) {
        scheduleLivePresentationCatchUp();
    }
    else if (auto* window = getMainWindow()) {
        window->updateActions(true);
    }
    FC_LOG(Obj.getFullName() << " touched");
}

void Document::addViewProvider(Gui::ViewProviderDocumentObject* vp)
{
    // Hint: The undo/redo first adds the view provider to the Gui
    // document before adding the objects to the App document.

    // the view provider is added by TransactionViewProvider and an
    // object can be there only once
    assert(d->_ViewProviderMap.find(vp->getObject()) == d->_ViewProviderMap.end());
    vp->setStatus(Detach, false);
    d->_ViewProviderMap[vp->getObject()] = vp;
    d->_CoinMap[vp->getRoot()] = vp;
}

void Document::notifyCameraActivity()
{
    if (!d->_pcDocument || d->_pcDocument->testStatus(App::Document::Restoring)) {
        return;
    }
    signalCameraActivity(*this);
}

void Document::setModified(bool b)
{
    d->_pcDocument->setCompatibilityFileModified(
        b, App::DocumentFileChangeOwnership::Sticky);
    slotFileChangeStateChanged(*d->_pcDocument);
}

void Document::slotFileChangeStateChanged(const App::Document& document)
{
    if (&document != d->_pcDocument) {
        return;
    }
    const bool modified = document.hasPendingFileChanges()
        || document.lastCanonicalSaveFailed();
    const bool modifiedChanged = d->_isModified != modified;
    d->_isModified = modified;

    std::list<MDIView*> mdis = getMDIViews();
    for (auto& mdi : mdis) {
        if (modifiedChanged) {
            mdi->setWindowModified(modified);
        }
        mdi->setWindowTitle(mdi->windowTitle());
    }
}

void Document::slotSaveOutcome(const App::Document& document,
                               const App::DocumentSaveOutcome& outcome)
{
    if (&document != d->_pcDocument) {
        return;
    }

    const bool canonicalWrite = outcome.disposition == App::DocumentSaveDisposition::Written
        && outcome.intent != App::DocumentSaveIntent::Copy
        && outcome.intent != App::DocumentSaveIntent::Recovery;
    const bool durableSaveAsAdoption = outcome.intent == App::DocumentSaveIntent::SaveAs
        && outcome.disposition == App::DocumentSaveDisposition::Written
        && outcome.fileWritten && outcome.durabilityVerified;
    if (durableSaveAsAdoption
        && (d->appliedIdentityFileName != document.FileName.getStrValue()
            || d->appliedIdentityLabel != document.Label.getStrValue())) {
        onRelabel();
    }
    if (d->pendingPresentationSave) {
        const auto status = d->sharedPresentationRevisions.markPersisted(
            *d->pendingPresentationSave,
            canonicalWrite ? SharedPresentationSaveDisposition::Succeeded
                           : SharedPresentationSaveDisposition::Abandoned);
        d->pendingPresentationSave.reset();
        if (canonicalWrite && status != SharedPresentationPersistStatus::Marked) {
            d->sharedPresentationRevisions.markInconsistentAfterUnpublishedMutation();
            FC_ERR("Cannot advance shared-presentation persisted marker after save");
        }
    }
    // The window layout is GUI state, not model content. A change-aware save
    // that wrote nothing because the model was already persisted still has to
    // record where the user put the window -- otherwise moving or resizing a
    // document window and saving silently loses the layout. Only a copy or a
    // recovery snapshot, which target a path the document does not adopt, are
    // left alone.
    const bool persistWindowLayout =
        (outcome.disposition == App::DocumentSaveDisposition::Written
         || outcome.disposition == App::DocumentSaveDisposition::Unchanged)
        && outcome.intent != App::DocumentSaveIntent::Copy
        && outcome.intent != App::DocumentSaveIntent::Recovery;
    if (persistWindowLayout) {
        const auto& savedPath = outcome.targetPath.empty() ? outcome.canonicalPath
                                                           : outcome.targetPath;
        WindowLayout::save(*this, savedPath);
    }
}

bool Document::isModified() const
{
    return d->_pcDocument->hasPendingFileChanges()
        || d->_pcDocument->lastCanonicalSaveFailed();
}

const std::string& Document::externalFileChangePath() const
{
    return d->appliedIdentityFileName;
}

const std::string& Document::acknowledgedExternalFileChangeSignature() const
{
    return d->acknowledgedExternalFileChange;
}

void Document::acknowledgeExternalFileChange(std::string signature)
{
    d->acknowledgedExternalFileChange.swap(signature);
}
void Document::setWorkbench(const std::string& name)
{
    d->_workbenchName = name;
}
std::string Document::workbench() const
{
    return d->_workbenchName;
}

bool Document::isAboutToClose() const
{
    return d->_isClosing;
}

ViewProviderDocumentObject* Document::getViewProviderByPathFromTail(SoPath* path) const
{
    // Get the lowest root node in the pick path!
    for (int i = 0; i < path->getLength(); i++) {
        SoNode* node = path->getNodeFromTail(i);
        if (node->isOfType(SoSeparator::getClassTypeId())) {
            auto it = d->_CoinMap.find(static_cast<SoSeparator*>(node));
            if (it != d->_CoinMap.end()) {
                return it->second;
            }
        }
    }

    return nullptr;
}

ViewProviderDocumentObject* Document::getViewProviderByPathFromHead(SoPath* path) const
{
    for (int i = 0; i < path->getLength(); i++) {
        SoNode* node = path->getNode(i);
        if (node->isOfType(SoSeparator::getClassTypeId())) {
            auto it = d->_CoinMap.find(static_cast<SoSeparator*>(node));
            if (it != d->_CoinMap.end()) {
                return it->second;
            }
        }
    }

    return nullptr;
}

ViewProviderDocumentObject* Document::getViewProvider(SoNode* node) const
{
    if (!node || !node->isOfType(SoSeparator::getClassTypeId())) {
        return nullptr;
    }
    auto it = d->_CoinMap.find(static_cast<SoSeparator*>(node));
    if (it != d->_CoinMap.end()) {
        return it->second;
    }
    return nullptr;
}

std::vector<std::pair<ViewProviderDocumentObject*, int>> Document::getViewProvidersByPath(
    SoPath* path
) const
{
    std::vector<std::pair<ViewProviderDocumentObject*, int>> ret;
    for (int i = 0; i < path->getLength(); i++) {
        SoNode* node = path->getNodeFromTail(i);
        if (node->isOfType(SoSeparator::getClassTypeId())) {
            auto it = d->_CoinMap.find(static_cast<SoSeparator*>(node));
            if (it != d->_CoinMap.end()) {
                ret.emplace_back(it->second, i);
            }
        }
    }
    return ret;
}

App::Document* Document::getDocument() const
{
    return d->_pcDocument;
}

void Document::slotChangedViewObject(const Gui::ViewProvider& viewProvider,
                                     const App::Property& property)
{
    const bool propertyStatusChange = Application::Instance
        && Application::Instance->currentNotificationIsPropertyStatusChange(
            viewProvider, property);
    if (property.testStatus(App::Property::PropNoPersist)
        || (!propertyStatusChange
            && (property.testStatus(App::Property::NoModify)
                || property.testStatus(App::Property::Transient)
                || property.testStatus(App::Property::PropTransient)))) {
        return;
    }
    if (d->sharedPresentationPublicationSuppressed
        && (!Application::Instance
            || Application::Instance->suppressCurrentSharedPresentationPublication())) {
        return;
    }
    // Gui::Document forwards App-property changes through the same application
    // signal after updating the ViewProvider.  Count only the provider-owned
    // property notification so a synchronized Visibility change publishes one
    // presentation revision rather than both the change and its App echo.
    if (property.getContainer() != &viewProvider) {
        return;
    }

    std::string stableIdentity;
    if (const auto* objectView =
            dynamic_cast<const ViewProviderDocumentObject*>(&viewProvider)) {
        const auto* object = objectView->getObject();
        if (!object || object->getDocument() != d->_pcDocument) {
            return;
        }
        stableIdentity = d->_pcDocument->collaborationObjectIdentity(*object);
    }
    else {
        // Annotation map names are reusable and currently have no incarnation
        // identity.  Exclude them until their provider lifecycle can supply a
        // stable identity that cannot validate across replacement.
        return;
    }

    const char* propertyName = property.getName();
    if (stableIdentity.empty() || !propertyName || *propertyName == '\0') {
        return;
    }

    try {
        syncSharedPresentationIdentity();
        static_cast<void>(d->sharedPresentationRevisions.publish(
            {{std::move(stableIdentity), propertyName}}));
    }
    catch (const Base::Exception& exception) {
        d->sharedPresentationRevisions.markInconsistentAfterUnpublishedMutation();
        FC_ERR("Cannot publish shared-presentation revision: " << exception.what());
    }
    catch (const std::exception& exception) {
        d->sharedPresentationRevisions.markInconsistentAfterUnpublishedMutation();
        FC_ERR("Cannot publish shared-presentation revision: " << exception.what());
    }
}

CollaborationCompatibilityMutationOutcome Document::executeCompatibilityMutation(
    CollaborationCompatibilityMutationDeclaration declaration,
    CollaborationCompatibilityMutationCallback callback)
{
    return d->collaborationCompatibilityAdapter.execute(
        std::move(declaration),
        [this](const CollaborationCompatibilityMutationDeclaration& admitted,
               CollaborationCompatibilityMutationCallback&& mutationCallback) {
            try {
                App::DocumentCommitResult result;
                if (admitted.kind
                    == CollaborationCompatibilityMutationKind::SharedPresentation) {
                    result = d->_pcDocument->collaborationService()
                                 .serializeCompatibilityCallback(
                                     std::move(mutationCallback));
                }
                else {
                    App::CollaborationCompatibilityMutation mutation;
                    if (admitted.kind == CollaborationCompatibilityMutationKind::Model) {
                        mutation.scope = App::CollaborationCompatibilityScope::ObjectModel;
                        mutation.objectName = admitted.objectName;
                        mutation.stableObjectIdentity = admitted.stableObjectIdentity;
                        mutation.propertyName = admitted.propertyName;
                    }
                    else {
                        mutation.scope = App::CollaborationCompatibilityScope::UnknownModel;
                    }
                    result = d->_pcDocument->collaborationService()
                                 .commitCompatibilityMutation(
                                     std::move(mutation),
                                     std::move(mutationCallback));
                }
                if (result.committed()) {
                    return CollaborationCompatibilityMutationOutcome {
                        CollaborationCompatibilityMutationStatus::Completed,
                        result.message};
                }
                std::string diagnostic = App::documentCommitStatusName(result.status);
                if (!result.message.empty()) {
                    diagnostic += ": ";
                    diagnostic += result.message;
                }
                const bool failed = result.status == App::DocumentCommitStatus::ApplyFailed
                    || result.status == App::DocumentCommitStatus::RecomputeFailed
                    || result.status == App::DocumentCommitStatus::PostconditionFailed
                    || result.status == App::DocumentCommitStatus::PublicationFailed
                    || result.status == App::DocumentCommitStatus::RollbackFailed;
                return CollaborationCompatibilityMutationOutcome {
                    failed ? CollaborationCompatibilityMutationStatus::CommitFailed
                           : CollaborationCompatibilityMutationStatus::CommitRejected,
                    std::move(diagnostic)};
            }
            catch (const Base::Exception& exception) {
                return CollaborationCompatibilityMutationOutcome {
                    CollaborationCompatibilityMutationStatus::CommitFailed,
                    exception.what()};
            }
            catch (const std::exception& exception) {
                return CollaborationCompatibilityMutationOutcome {
                    CollaborationCompatibilityMutationStatus::CommitFailed,
                    exception.what()};
            }
            catch (...) {
                return CollaborationCompatibilityMutationOutcome {
                    CollaborationCompatibilityMutationStatus::CommitFailed,
                    "unknown compatibility mutation failure"};
            }
        },
        std::move(callback));
}

void Document::syncSharedPresentationIdentity() const
{
    const auto identity = d->_pcDocument->collaborationIdentity();
    d->sharedPresentationRevisions.bindDocumentIdentity(
        identity.instanceId, identity.lifecycleEpoch);
}

SharedPresentationRevisionIndex& Document::sharedPresentationRevisions()
{
    syncSharedPresentationIdentity();
    return d->sharedPresentationRevisions;
}

const SharedPresentationRevisionIndex& Document::sharedPresentationRevisions() const
{
    syncSharedPresentationIdentity();
    return d->sharedPresentationRevisions;
}

DocumentPresentationCache& Document::presentationCache()
{
    const auto identity = d->_pcDocument->collaborationIdentity();
    d->presentationCache.bindDocumentIdentity(
        identity.instanceId, identity.lifecycleEpoch);
    return d->presentationCache;
}

const DocumentPresentationCache& Document::presentationCache() const
{
    const auto identity = d->_pcDocument->collaborationIdentity();
    d->presentationCache.bindDocumentIdentity(
        identity.instanceId, identity.lifecycleEpoch);
    return d->presentationCache;
}

PresentationApplyScheduler& Document::presentationApplyScheduler()
{
    if (!d->presentationApplyScheduler) {
        d->presentationApplyScheduler =
            std::make_unique<PresentationApplyScheduler>(d->presentationCache);
    }
    return *d->presentationApplyScheduler;
}

PresentationApplyPumpResult Document::pumpPresentationApply(const int budgetMs)
{
    const auto result = presentationApplyScheduler().pump(budgetMs);
    if (result.committedRevision) {
        // The committed root is not pickable and only bridges until the live
        // view providers catch up (a busy lane prefers it regardless, see
        // syncCommittedPresentationInViewers()). If the live catch-up already
        // ran before this revision was applied, nothing would clear the
        // preference again and picking would stay dead until the next change.
        d->_preferCommittedPresentation = d->_livePresentationCatchUpQueued;
    }
    syncCommittedPresentationInViewers();
    return result;
}

bool Document::prefersCommittedPresentation() const noexcept
{
    return d->_preferCommittedPresentation;
}

void Document::syncCommittedPresentationInViewers()
{
    SoSeparator* committedRoot = presentationCache().committedCoinRoot();
    const bool preferCommitted = committedRoot != nullptr
        && (d->_preferCommittedPresentation
            || documentExecutionLaneBusy(*d->_pcDocument));
    bool committedInstalled = false;
    for (auto* view : d->baseViews) {
        auto* inventorView = dynamic_cast<View3DInventor*>(view);
        if (!inventorView) {
            continue;
        }
        if (auto* viewer = inventorView->getViewer()) {
            // When not preferring committed, uninstall the committed Coin
            // sibling so live objectGroup is the only navigable geometry.
            viewer->installCommittedPresentationRoot(
                preferCommitted ? committedRoot : nullptr, preferCommitted);
            committedInstalled = committedInstalled || preferCommitted;
        }
    }
    d->_committedPresentationInstalled = committedInstalled;
}

void Document::enqueuePresentationDelta(PresentationDelta&& delta)
{
    presentationApplyScheduler().enqueue(std::move(delta));
    // Ensure the ~4 ms pump keeps running across event-loop turns.
    if (auto* main = getMainWindow()) {
        main->updateActions(/*delay=*/true);
    }
}

void Document::publishPresentationRevisionFromModel()
{
    if (App::hasDocumentPresentationBoundaryCallback()) {
        return;
    }
    auto& cache = presentationCache();
    const auto identity = d->_pcDocument->collaborationIdentity();
    cache.bindDocumentIdentity(identity.instanceId, identity.lifecycleEpoch);

    PresentationDelta delta;
    delta.revision.documentInstanceId = identity.instanceId;
    delta.revision.lifecycleEpoch = identity.lifecycleEpoch;
    delta.revision.sequence = cache.committedSequence() + 1;
    delta.revision.sourceModelRevision =
        d->_pcDocument->collaborationRevisions().current(
            App::DocumentRevisionKey::documentStructure());
    if (delta.revision.sourceModelRevision == 0) {
        delta.revision.sourceModelRevision = delta.revision.sequence;
    }
    delta.status.revision = delta.revision;
    delta.status.state = DocumentPresentationState::Applying;
    delta.status.statusMessage = "presentation revision captured at recompute boundary";

    for (const auto& entry : d->_ViewProviderMap) {
        const App::DocumentObject* object = entry.first;
        ViewProviderDocumentObject* provider = entry.second;
        if (!object || !provider) {
            continue;
        }
        const std::string stableIdentity =
            d->_pcDocument->collaborationObjectIdentity(*object);

        PresentationTreeNode node;
        node.stableObjectIdentity = stableIdentity;
        node.label = object->Label.getValue();
        node.visible = provider->isShow();
        delta.tree.push_back(std::move(node));

        const auto captureDisplayProperty =
            [&](const char* propertyName, const std::string& displayValue) {
                if (propertyName == nullptr || displayValue.empty()) {
                    return;
                }
                PresentationPropertyValue propertyValue;
                propertyValue.stableObjectIdentity = stableIdentity;
                propertyValue.propertyName = propertyName;
                propertyValue.displayValue = displayValue;
                delta.properties.push_back(std::move(propertyValue));
            };
        captureDisplayProperty("Label", object->Label.getValue());
        captureDisplayProperty("Label2", object->Label2.getValue());
        captureDisplayProperty(
            "Visibility",
            object->Visibility.getValue() ? std::string("true") : std::string("false"));

        const bool adaptedProvider =
            provider->presentationClassification()
            == ViewProviderPresentationClassification::Adapted;
        const auto featureAdmission =
            GuiPythonGate::verifyFeaturePythonExecution(*object);
        if (adaptedProvider && featureAdmission.executed()) {
            const auto admission =
                GuiPythonGate::verifyViewProviderPythonExecution(*provider);
            if (!admission.executed()) {
                continue;
            }
            ViewProviderPresentationCaptureRequest request;
            request.stableObjectIdentity = stableIdentity;
            PresentationRenderBuffer buffer;
            if (provider->capturePresentationRenderBuffer(request, buffer)) {
                delta.renderBuffers.push_back(std::move(buffer));
            }
        }
    }

    enqueuePresentationDelta(std::move(delta));
}

void Document::publishSharedPresentationSchemaMutation(
    const Gui::ViewProvider& viewProvider,
    std::string_view propertyName,
    std::string_view secondPropertyName) noexcept
{
    try {
        const auto* objectView =
            dynamic_cast<const ViewProviderDocumentObject*>(&viewProvider);
        const auto* object = objectView ? objectView->getObject() : nullptr;
        if (!object || object->getDocument() != d->_pcDocument
            || propertyName.empty()) {
            return;
        }
        const std::string stableIdentity =
            d->_pcDocument->collaborationObjectIdentity(*object);
        std::vector<SharedPresentationRevisionKey> keys;
        keys.reserve(secondPropertyName.empty() ? 1U : 2U);
        keys.push_back({stableIdentity, std::string(propertyName)});
        if (!secondPropertyName.empty() && secondPropertyName != propertyName) {
            keys.push_back({stableIdentity, std::string(secondPropertyName)});
        }
        syncSharedPresentationIdentity();
        static_cast<void>(d->sharedPresentationRevisions.publish(keys));
    }
    catch (const Base::Exception& exception) {
        d->sharedPresentationRevisions.markInconsistentAfterUnpublishedMutation();
        FC_ERR("Cannot publish shared-presentation schema revision: " << exception.what());
    }
    catch (const std::exception& exception) {
        d->sharedPresentationRevisions.markInconsistentAfterUnpublishedMutation();
        FC_ERR("Cannot publish shared-presentation schema revision: " << exception.what());
    }
    catch (...) {
        d->sharedPresentationRevisions.markInconsistentAfterUnpublishedMutation();
        FC_ERR("Cannot publish shared-presentation schema revision");
    }
}

SharedPresentationCommitResult Document::commitSharedPresentation(
    SharedPresentationCommitRequest request,
    SharedPresentationCommitCallbacks callbacks)
{
    try {
        Gui::requireMainThread("Gui::Document::commitSharedPresentation");
    }
    catch (const Base::Exception& exception) {
        SharedPresentationCommitResult result;
        result.status = SharedPresentationCommitStatus::SerializationFailed;
        result.diagnostic = exception.what();
        return result;
    }
    auto lifecyclePin = d->_pcDocument->collaborationService().pinDocumentAccess();
    if (!lifecyclePin) {
        SharedPresentationCommitResult result;
        result.status = SharedPresentationCommitStatus::StaleDocument;
        result.diagnostic = "document close has sealed shared-presentation access";
        return result;
    }
    try {
        d->_pcDocument->beginCollaborationStableReadCapture();
    }
    catch (const Base::Exception& exception) {
        SharedPresentationCommitResult result;
        result.status = SharedPresentationCommitStatus::SerializationFailed;
        result.diagnostic = exception.what();
        return result;
    }
    App::Document* const structurallyPinnedDocument = d->_pcDocument;
    const auto structuralReplayBlock = qScopeGuard([structurallyPinnedDocument]() {
        structurallyPinnedDocument->finishCollaborationStableReadCapture();
    });
    if (d->sharedPresentationCommitActive) {
        SharedPresentationCommitResult result;
        result.status = SharedPresentationCommitStatus::SerializationFailed;
        result.diagnostic = "nested shared-presentation commits are not admitted";
        return result;
    }

    syncSharedPresentationIdentity();
    callbacks.validateAppRevisions = [this](const auto& observations) {
        return d->_pcDocument->collaborationRevisions().validate(observations);
    };
    std::optional<App::DocumentCommitResult> atomicBoundaryResult;
    auto allowedGuiWrites = request.presentationWrites;
    std::sort(allowedGuiWrites.begin(), allowedGuiWrites.end());
    allowedGuiWrites.erase(
        std::unique(allowedGuiWrites.begin(), allowedGuiWrites.end()),
        allowedGuiWrites.end());
    callbacks.makeAppDurable = [this]() {
        if (Application::Instance
            && Application::Instance->sharedPresentationNotificationAuditViolated()) {
            return SharedPresentationStepResult {
                false,
                "atomic presentation callback changed an undeclared GUI property"};
        }
        const auto committed = d->_pcDocument->collaborationService()
                                   .commitAtomicCompatibilityTransaction();
        if (committed.committed && Application::Instance) {
            Application::Instance->markSharedPresentationAppDurable();
        }
        return SharedPresentationStepResult {
            committed.committed,
            committed.diagnostic.empty() && !committed.committed
                ? "native App transaction could not commit"
                : committed.diagnostic};
    };
    if (!callbacks.serialize) {
        std::vector<App::CollaborationAtomicPresentationWrite> allowedAppWrites;
        allowedAppWrites.reserve(request.presentationWrites.size());
        for (const auto& write : request.presentationWrites) {
            allowedAppWrites.push_back({write.stableObjectIdentity, write.propertyName});
        }
        callbacks.serialize = [this,
                               &atomicBoundaryResult,
                               allowedAppWrites = std::move(allowedAppWrites)](
                                  SharedPresentationCommitWork&& work,
                                  SharedPresentationCommitCompletion&& complete) mutable {
            if (App::DocumentWouldBlock::isGuiThread()) {
                throw App::DocumentWouldBlock(
                    "DocumentWouldBlock on GUI thread; use DocumentHandle::trySubmit() "
                    "or async document APIs instead of synchronous "
                    "serializeAtomicCompatibilityCallback");
            }
            auto serialized = d->_pcDocument->collaborationService()
                                  .serializeAtomicCompatibilityCallback(
                                      std::move(allowedAppWrites),
                                      [&]() {
                                          work();
                                          complete({true, {}});
                                      });
            atomicBoundaryResult.emplace(std::move(serialized));
        };
    }

    d->sharedPresentationCommitActive = true;
    const auto finishCommit = qScopeGuard([this] {
        d->sharedPresentationCommitActive = false;
    });
    if (!Application::Instance) {
        SharedPresentationCommitResult result;
        result.status = SharedPresentationCommitStatus::SerializationFailed;
        result.diagnostic = "GUI application is unavailable";
        return result;
    }
    struct NotificationBarrier final
    {
        ~NotificationBarrier()
        {
            finish(false);
        }
        void finish(bool committed) noexcept
        {
            if (active) {
                application.finishSharedPresentationNotificationBarrier(committed);
                publicationSuppressed = false;
                active = false;
            }
        }
        Application& application;
        bool& publicationSuppressed;
        bool active {false};
    } notificationBarrier {*Application::Instance, d->sharedPresentationPublicationSuppressed};

    // currentIdentity is the first operation inside admitted work. Starting
    // the GUI audit here leaves typed admission retries free to run independent
    // idle refreshes, including their own presentation publications. The
    // coordinator protects callback lifetime and rejects duplicate/late work.
    std::exception_ptr notificationBarrierStartupFailure;
    callbacks.currentIdentity =
        [this, &notificationBarrier, &notificationBarrierStartupFailure,
         allowedGuiWrites = std::move(allowedGuiWrites)] {
            App::MainThreadSignalConfig::invoke([&] {
                if (notificationBarrier.active) {
                    return;
                }
                App::Document* const appDocument = d->_pcDocument;
                try {
                    Application::Instance->beginSharedPresentationNotificationBarrier(
                        [appDocument, allowedGuiWrites](
                            const Gui::ViewProvider& viewProvider,
                            const App::Property& property) {
                            // App-property echoes use the same application signal but are
                            // audited independently by the App transaction boundary.
                            if (property.getContainer() != &viewProvider) {
                                return true;
                            }
                            const auto* objectView =
                                dynamic_cast<const ViewProviderDocumentObject*>(&viewProvider);
                            const auto* object = objectView ? objectView->getObject() : nullptr;
                            const char* propertyName = property.getName();
                            if (!object || object->getDocument() != appDocument
                                || !propertyName || *propertyName == '\0') {
                                return false;
                            }
                            const SharedPresentationRevisionKey observed {
                                appDocument->collaborationObjectIdentity(*object), propertyName};
                            return std::binary_search(allowedGuiWrites.begin(),
                                                      allowedGuiWrites.end(),
                                                      observed);
                        });
                }
                catch (...) {
                    notificationBarrierStartupFailure = std::current_exception();
                    throw;
                }
                notificationBarrier.publicationSuppressed = true;
                notificationBarrier.active = true;
            }, true);
            return std::optional<App::DocumentIdentity> {
                d->_pcDocument->collaborationIdentity()};
        };

    // StatusBits are not part of TransactionObject's ordinary value payload.
    // Always attempt the caller's GUI rollback, then restore every status-only
    // transition captured by the GUI barrier. Either failure is authoritative.
    if (callbacks.rollbackGuiMutation) {
        auto suppliedRollback = std::move(callbacks.rollbackGuiMutation);
        callbacks.rollbackGuiMutation =
            [application = Application::Instance,
             suppliedRollback = std::move(suppliedRollback)]() mutable {
                SharedPresentationStepResult suppliedResult;
                std::exception_ptr suppliedException;
                try {
                    suppliedResult = suppliedRollback();
                }
                catch (...) {
                    suppliedException = std::current_exception();
                }

                std::string statusDiagnostic;
                const bool statusesRestored =
                    application->restoreSharedPresentationPropertyStatuses(statusDiagnostic);
                if (!suppliedException && suppliedResult.succeeded && statusesRestored) {
                    return SharedPresentationStepResult {true, {}};
                }

                std::string diagnostic;
                const auto append = [&](std::string_view detail) {
                    if (detail.empty()) {
                        return;
                    }
                    if (!diagnostic.empty()) {
                        diagnostic += "; ";
                    }
                    diagnostic += detail;
                };
                if (suppliedException) {
                    try {
                        std::rethrow_exception(suppliedException);
                    }
                    catch (const Base::Exception& exception) {
                        append(std::string("caller GUI rollback raised: ") + exception.what());
                    }
                    catch (const std::exception& exception) {
                        append(std::string("caller GUI rollback raised: ") + exception.what());
                    }
                    catch (...) {
                        append("caller GUI rollback raised an unknown exception");
                    }
                }
                else if (!suppliedResult.succeeded) {
                    append(suppliedResult.diagnostic.empty()
                               ? std::string_view("caller GUI rollback reported failure")
                               : std::string_view(suppliedResult.diagnostic));
                }
                if (!statusesRestored) {
                    append(statusDiagnostic.empty()
                               ? std::string_view("property status rollback failed")
                               : std::string_view(statusDiagnostic));
                }
                return SharedPresentationStepResult {false, std::move(diagnostic)};
            };
    }

    auto result = d->sharedPresentationCoordinator.commit(
        d->sharedPresentationRevisions, request, callbacks);
    // Only barrier startup failures are serialization failures. Exceptions from
    // the actual lifecycle query retain the coordinator's StaleDocument result.
    if (notificationBarrierStartupFailure
        && result.status == SharedPresentationCommitStatus::StaleDocument) {
        result.status = SharedPresentationCommitStatus::SerializationFailed;
        result.diagnostic = "shared-presentation notification barrier startup failed: ";
        try {
            std::rethrow_exception(notificationBarrierStartupFailure);
        }
        catch (const Base::Exception& exception) {
            result.diagnostic += exception.what();
        }
        catch (const std::exception& exception) {
            result.diagnostic += exception.what();
        }
        catch (...) {
            result.diagnostic += "unknown exception";
        }
    }
    if (atomicBoundaryResult
        && atomicBoundaryResult->status == App::DocumentCommitStatus::RollbackFailed) {
        result.status = SharedPresentationCommitStatus::RollbackFailed;
        result.diagnostic = App::documentCommitStatusName(atomicBoundaryResult->status);
        if (!atomicBoundaryResult->message.empty()) {
            result.diagnostic += ": ";
            result.diagnostic += atomicBoundaryResult->message;
        }
    }
    notificationBarrier.finish(result.publishedPresentation.has_value());
    return result;
}

std::optional<PersonalViewContext>
Document::personalViewContext(const std::string& actorId) const
{
    return d->personalViewContexts.snapshot(actorId);
}

bool Document::removePersonalViewContext(const std::string& actorId)
{
    return d->personalViewContexts.remove(actorId);
}

PersonalViewRenderStatus Document::applyPersonalViewContext(
    const std::string& actorId,
    const PersonalViewRendererCallbacks& renderer) const
{
    Gui::requireMainThread("Gui::Document::applyPersonalViewContext");
    return d->personalViewContexts.applyAndRender(actorId, renderer);
}

namespace
{

struct PersonalSelectionTarget
{
    std::string document;
    std::string object;
    std::string subname;
};

PersonalSelectionTarget parsePersonalSelectionTarget(const App::Document& document,
                                                     const PersonalViewContext& context,
                                                     const std::string& encoded)
{
    if (encoded.empty()) {
        throw Base::ValueError("personal selection path must not be empty");
    }
    PersonalSelectionTarget target;
    const auto separator = encoded.find('#');
    const std::string objectPath = separator == std::string::npos
        ? encoded
        : encoded.substr(separator + 1);
    target.document = separator == std::string::npos
        ? (context.activeDocument.empty() ? document.getName() : context.activeDocument)
        : encoded.substr(0, separator);
    if (target.document != document.getName()) {
        throw Base::ValueError("personal selection path targets a foreign document");
    }
    const auto subSeparator = objectPath.find('.');
    target.object = objectPath.substr(0, subSeparator);
    target.subname = subSeparator == std::string::npos
        ? std::string {}
        : objectPath.substr(subSeparator + 1);
    auto* object = document.getObject(target.object.c_str());
    if (!object) {
        throw Base::ValueError("personal selection path targets an unknown object");
    }
    if (!target.subname.empty() && !object->getSubObject(target.subname.c_str())) {
        throw Base::ValueError("personal selection path targets an unknown subobject");
    }
    return target;
}

}  // namespace

void Document::storePersonalViewContext(std::string actorId, PersonalViewContext context)
{
    // Resolve and store on the serial model owner, so no object can disappear
    // while its binding is copied. Deferred GUI retirement needs only tokens
    // under the store mutex, and never waits for or reads the live model.
    if (auto* lane = d->_pcDocument->executionLane(); lane && !lane->isOwnerThread()) {
        return lane->dispatchToOwner(
            [this, actorId = std::move(actorId), context = std::move(context)]() mutable {
                storePersonalViewContext(std::move(actorId), std::move(context));
            });
    }
    d->personalViewContexts.store(std::move(actorId), std::move(context),
        [this](const PersonalViewContext& value, const std::string& path) {
            PersonalViewContextStore::SelectionIdentity identity {};
            try {
                // Use the same document qualification and path parsing as projection.
                const auto target = parsePersonalSelectionTarget(*d->_pcDocument, value, path);
                auto* root = d->_pcDocument->getObject(target.object.c_str());
                App::ElementNamePair elementName;
                auto* resolved = App::GeoFeature::resolveElement(
                    root, target.subname.c_str(), elementName);
                identity = {reinterpret_cast<std::uintptr_t>(root),
                            reinterpret_cast<std::uintptr_t>(resolved)};
            }
            catch (const Base::ValueError&) {
                // Storage remains an opaque value boundary. Invalid/foreign
                // paths are diagnosed by projection, never matched by name.
            }
            return identity;
        });
}

namespace
{

std::vector<PersonalSelectionTarget> personalSelectionTargets(
    const App::Document& document,
    const PersonalViewContext& context)
{
    std::vector<PersonalSelectionTarget> targets;
    targets.reserve(context.selectionPaths.size());
    for (const auto& path : context.selectionPaths) {
        targets.push_back(parsePersonalSelectionTarget(document, context, path));
    }
    return targets;
}

PersonalViewContext captureViewerSelection(const App::Document& document)
{
    PersonalViewContext context;
    context.activeDocument = document.getName();
    const auto selected = Selection().getSelectionEx(
        document.getName(), App::DocumentObject::getClassTypeId(), ResolveMode::NoResolve);
    for (const auto& item : selected) {
        if (item.getSubNames().empty()) {
            context.selectionPaths.emplace_back(item.getFeatName());
        }
        else {
            for (const auto& subname : item.getSubNames()) {
                context.selectionPaths.emplace_back(
                    std::string(item.getFeatName()) + "." + subname);
            }
        }
    }
    const auto& preselection = Selection().getPreselection();
    if (preselection.pDocName && preselection.pObjectName
        && std::string_view(document.getName()) == preselection.pDocName) {
        std::string path(preselection.pObjectName);
        if (preselection.pSubName && *preselection.pSubName) {
            path += ".";
            path += preselection.pSubName;
        }
        context.preselectionPath = std::move(path);
    }
    return context;
}

void projectViewerSelection(View3DInventorViewer& viewer,
                            const App::Document& document,
                            const PersonalViewContext& context)
{
    const auto targets = personalSelectionTargets(document, context);
    std::optional<PersonalSelectionTarget> preselection;
    if (context.preselectionPath) {
        preselection.emplace(
            parsePersonalSelectionTarget(document, context, *context.preselectionPath));
    }

    viewer.onSelectionChanged(
        SelectionChanges(SelectionChanges::RmvPreselect, document.getName()));
    viewer.onSelectionChanged(
        SelectionChanges(SelectionChanges::ClrSelection, document.getName()));
    for (const auto& target : targets) {
        viewer.onSelectionChanged(SelectionChanges(SelectionChanges::AddSelection,
                                                   target.document,
                                                   target.object,
                                                   target.subname));
    }
    if (preselection) {
        viewer.onSelectionChanged(SelectionChanges(SelectionChanges::SetPreselect,
                                                   preselection->document,
                                                   preselection->object,
                                                   preselection->subname,
                                                   {},
                                                   0,
                                                   0,
                                                   0,
                                                   SelectionChanges::MsgSource::Internal));
    }
}

View3DInventor* resolvePersonalRenderView(const Document& document,
                                         const PersonalViewContext& context)
{
    if (!context.activeDocument.empty()
        && context.activeDocument != document.getDocument()->getName()) {
        throw Base::ValueError("personal context targets a foreign active document");
    }
    const auto views = document.getMDIViews();
    if (!context.activeView.empty()) {
        for (auto* candidate : views) {
            auto* view = dynamic_cast<View3DInventor*>(candidate);
            if (view
                && (view->objectName().toStdString() == context.activeView
                    || view->windowTitle().toStdString() == context.activeView)) {
                return view;
            }
        }
        throw Base::ValueError("personal context targets an unknown 3D view");
    }
    if (auto* active = dynamic_cast<View3DInventor*>(document.getActiveView())) {
        return active;
    }
    for (auto* candidate : views) {
        if (auto* view = dynamic_cast<View3DInventor*>(candidate)) {
            return view;
        }
    }
    throw Base::RuntimeError("personal context rendering requires an existing 3D view");
}

void validatePersonalInventorText(
    std::string_view payload,
    std::initializer_list<std::string_view> allowedNodeTypes,
    std::size_t maximumNodes)
{
    std::size_t braceDepth = 0;
    std::size_t bracketDepth = 0;
    std::size_t nodeCount = 0;
    std::string_view lastIdentifier;
    bool inComment = false;
    for (std::size_t index = 0; index < payload.size();) {
        const unsigned char byte = static_cast<unsigned char>(payload[index]);
        if (inComment) {
            if (byte == '\n' || byte == '\r') {
                inComment = false;
            }
            ++index;
            continue;
        }
        if (byte == '#') {
            inComment = true;
            ++index;
            continue;
        }
        if (byte == '"' || byte == '\'' || byte == '\0'
            || (byte < 0x20 && byte != '\n' && byte != '\r' && byte != '\t')
            || byte >= 0x7f) {
            throw Base::ValueError(
                "personal Inventor payload must be bounded plain ASCII without strings");
        }
        if (std::isalpha(byte) || byte == '_') {
            const auto start = index++;
            while (index < payload.size()) {
                const unsigned char next = static_cast<unsigned char>(payload[index]);
                if (!std::isalnum(next) && next != '_') {
                    break;
                }
                ++index;
            }
            lastIdentifier = payload.substr(start, index - start);
            if (lastIdentifier == "DEF" || lastIdentifier == "USE"
                || lastIdentifier == "PROTO" || lastIdentifier == "EXTERNPROTO"
                || lastIdentifier == "ROUTE" || lastIdentifier == "IMPORT"
                || lastIdentifier == "EXPORT") {
                throw Base::ValueError(
                    "personal Inventor payload cannot contain references or prototypes");
            }
            continue;
        }
        if (byte == '{') {
            if (std::ranges::find(allowedNodeTypes, lastIdentifier)
                == allowedNodeTypes.end()) {
                throw Base::ValueError(
                    "personal Inventor payload names a disallowed node type");
            }
            if (++nodeCount > maximumNodes || ++braceDepth > 64) {
                throw Base::ValueError("personal Inventor payload exceeds graph limits");
            }
            lastIdentifier = {};
        }
        else if (byte == '}') {
            if (braceDepth == 0) {
                throw Base::ValueError("personal Inventor payload has unbalanced braces");
            }
            --braceDepth;
            lastIdentifier = {};
        }
        else if (byte == '[') {
            if (++bracketDepth > 64) {
                throw Base::ValueError("personal Inventor payload exceeds field nesting limits");
            }
            lastIdentifier = {};
        }
        else if (byte == ']') {
            if (bracketDepth == 0) {
                throw Base::ValueError("personal Inventor payload has unbalanced brackets");
            }
            --bracketDepth;
            lastIdentifier = {};
        }
        ++index;
    }
    if (nodeCount == 0 || braceDepth != 0 || bracketDepth != 0) {
        throw Base::ValueError("personal Inventor payload is empty or unbalanced");
    }
}

CoinPtr<SoNode> parsePersonalCamera(const PersonalViewContext& context)
{
    if (context.camera.empty()) {
        if (!context.projection.empty()) {
            throw Base::ValueError(
                "personal projection requires a complete serialized camera");
        }
        return {};
    }
    validatePersonalInventorText(
        context.camera,
        {"OrthographicCamera",
         "PerspectiveCamera",
         "SoOrthographicCamera",
         "SoPerspectiveCamera"},
        1);
    SoInput input;
    input.setBuffer(context.camera.data(), context.camera.size());
    SoNode* parsed = nullptr;
    if (!SoDB::read(&input, parsed) || !parsed
        || !parsed->isOfType(SoCamera::getClassTypeId())) {
        throw Base::ValueError("personal camera is not a valid Inventor camera");
    }
    CoinPtr<SoNode> camera(parsed);
    const auto type = parsed->getTypeId();
    const bool orthographic = type == SoOrthographicCamera::getClassTypeId();
    const bool perspective = type == SoPerspectiveCamera::getClassTypeId();
    if (!orthographic && !perspective) {
        throw Base::ValueError("personal camera type is not supported");
    }
    if (!context.projection.empty()
        && context.projection != (orthographic ? "Orthographic" : "Perspective")) {
        throw Base::ValueError("personal projection does not match the serialized camera");
    }
    return camera;
}

bool safePersonalOverlayNode(const SoNode& node,
                             std::size_t depth,
                             std::size_t& count) noexcept
{
    if (depth > 64 || ++count > 10000) {
        return false;
    }
    const auto type = node.getTypeId();
    const bool group = type == SoSeparator::getClassTypeId()
        || type == SoGroup::getClassTypeId();
    const bool leaf = type == SoBaseColor::getClassTypeId()
        || type == SoMaterial::getClassTypeId()
        || type == SoDrawStyle::getClassTypeId()
        || type == SoCoordinate3::getClassTypeId()
        || type == SoLineSet::getClassTypeId();
    if (!group && !leaf) {
        return false;
    }
    if (group) {
        const auto& children = static_cast<const SoGroup&>(node);
        for (int index = 0; index < children.getNumChildren(); ++index) {
            if (!safePersonalOverlayNode(*children.getChild(index), depth + 1, count)) {
                return false;
            }
        }
    }
    return true;
}

CoinPtr<SoSeparator> parsePersonalOverlays(const PersonalViewContext& context)
{
    if (context.temporaryOverlays.empty()) {
        return {};
    }
    std::unordered_set<std::string> identifiers;
    identifiers.reserve(context.temporaryOverlays.size());
    std::size_t payloadBytes = 0;
    CoinPtr<SoSeparator> combined(new SoSeparator);
    for (const auto& overlay : context.temporaryOverlays) {
        if (overlay.identifier.empty() || !identifiers.insert(overlay.identifier).second) {
            throw Base::ValueError("personal overlays require distinct nonempty identifiers");
        }
        if (overlay.kind != "coin-v1") {
            throw Base::ValueError("personal overlay kind is not supported");
        }
        payloadBytes += overlay.payload.size();
        if (payloadBytes > 1024 * 1024) {
            throw Base::ValueError("personal overlay payload exceeds the native limit");
        }
        validatePersonalInventorText(
            overlay.payload,
            {"Separator",
             "Group",
             "BaseColor",
             "Material",
             "DrawStyle",
             "Coordinate3",
             "LineSet",
             "SoSeparator",
             "SoGroup",
             "SoBaseColor",
             "SoMaterial",
             "SoDrawStyle",
             "SoCoordinate3",
             "SoLineSet"},
            10000);
        SoInput input;
        input.setBuffer(overlay.payload.data(), overlay.payload.size());
        CoinPtr<SoSeparator> parsed(SoDB::readAll(&input));
        std::size_t nodeCount = 0;
        if (!parsed || !safePersonalOverlayNode(*parsed, 0, nodeCount)) {
            throw Base::ValueError("personal overlay contains an invalid or unsafe node graph");
        }
        combined->addChild(parsed.get());
    }
    return combined;
}

QColor personalRenderBackground(const std::string& value)
{
    if (value == "Current") {
        return {};
    }
    if (value == "Transparent") {
        return QColor(255, 255, 255, 0);
    }
    const QColor color(QString::fromStdString(value));
    if (!color.isValid()) {
        throw Base::ValueError("personal render background is invalid");
    }
    return color;
}

}  // namespace

std::optional<std::vector<std::uint8_t>> Document::renderPersonalViewContext(
    const std::string& actorId,
    const PersonalViewImageOptions& options) const
{
    Gui::requireMainThread("Gui::Document::renderPersonalViewContext");
    if ((options.width != -1 && (options.width < 1 || options.width > 4096))
        || (options.height != -1 && (options.height < 1 || options.height > 4096))
        || (options.width > 0 && options.height > 0
            && static_cast<std::uint64_t>(options.width)
                    * static_cast<std::uint64_t>(options.height)
                > 16U * 1024U * 1024U)
        || options.samples < -1 || options.samples > 64) {
        throw Base::ValueError("personal render image options exceed native limits");
    }
    const auto expected = d->personalViewContexts.snapshot(actorId);
    if (!expected) {
        return std::nullopt;
    }

    auto* view = resolvePersonalRenderView(*this, *expected);
    auto* viewer = view->getViewer();
    if (!viewer) {
        throw Base::RuntimeError("personal context target has no renderer");
    }
    auto* renderManager = viewer->getSoRenderManager();
    if (!renderManager) {
        throw Base::RuntimeError("personal context target has no render manager");
    }
    const auto viewport = renderManager->getViewportRegion().getViewportSizePixels();
    PersonalViewImageOptions effectiveOptions = options;
    effectiveOptions.width = options.width > 0 ? options.width : viewport[0];
    effectiveOptions.height = options.height > 0 ? options.height : viewport[1];
    effectiveOptions.samples = options.samples >= 0
        ? options.samples
        : View3DInventorViewer::getNumSamples();
    if (effectiveOptions.width < 1 || effectiveOptions.width > 4096
        || effectiveOptions.height < 1 || effectiveOptions.height > 4096
        || static_cast<std::uint64_t>(effectiveOptions.width)
                * static_cast<std::uint64_t>(effectiveOptions.height)
            > 16U * 1024U * 1024U
        || effectiveOptions.samples < 0 || effectiveOptions.samples > 64) {
        throw Base::ValueError(
            "effective personal render image options exceed native limits");
    }
    std::size_t selectionPayloadBytes = 0;
    if (expected->camera.size() > 1024 * 1024
        || expected->selectionPaths.size() > 10000
        || expected->temporaryOverlays.size() > 10000) {
        throw Base::ValueError("personal render context exceeds native limits");
    }
    for (const auto& path : expected->selectionPaths) {
        selectionPayloadBytes += path.size();
        if (path.size() > 4096 || selectionPayloadBytes > 1024 * 1024) {
            throw Base::ValueError("personal selection paths exceed native limits");
        }
    }
    if (expected->preselectionPath && expected->preselectionPath->size() > 4096) {
        throw Base::ValueError("personal preselection path exceeds native limits");
    }
    auto camera = parsePersonalCamera(*expected);
    auto overlays = parsePersonalOverlays(*expected);
    const QColor background = personalRenderBackground(options.background);
    std::vector<std::uint8_t> png;

    PersonalViewRendererCallbacks renderer;
    renderer.captureState = [this] {
        return captureViewerSelection(*d->_pcDocument);
    };
    renderer.applyState = [this, viewer, expected](const PersonalViewContext& context) {
        if (context != *expected) {
            throw Base::RuntimeError("personal context changed during render admission");
        }
        projectViewerSelection(*viewer, *d->_pcDocument, context);
    };
    renderer.render = [viewer,
                       &camera,
                       &overlays,
                       &png,
                       effectiveOptions,
                       background] {
        View3DInventorViewer::RenderImageOptions renderOptions;
        renderOptions.width = effectiveOptions.width;
        renderOptions.height = effectiveOptions.height;
        renderOptions.samples = effectiveOptions.samples;
        renderOptions.background = background;
        renderOptions.intent = View3DInventorViewer::RenderIntent::RasterCapture;
        const QImage image = viewer->renderToImage(
            renderOptions,
            dynamic_cast<SoCamera*>(camera.get()),
            overlays.get());
        if (image.isNull()) {
            throw Base::RuntimeError(
                "personal context renderer returned an empty image "
                "(OpenGL framebuffer capture unavailable or renderToImage failed)");
        }
        QByteArray encoded;
        QBuffer buffer(&encoded);
        if (!buffer.open(QIODevice::WriteOnly) || !image.save(&buffer, "PNG")) {
            throw Base::RuntimeError("personal context PNG encoding failed");
        }
        const auto* first = reinterpret_cast<const std::uint8_t*>(encoded.constData());
        png.assign(first, first + encoded.size());
    };
    renderer.restoreState = PersonalViewRestoreCallback(
        [this, viewer](const PersonalViewContext& prior) noexcept {
            try {
                projectViewerSelection(*viewer, *d->_pcDocument, prior);
            }
            catch (const std::exception& exception) {
                FC_ERR("Cannot restore viewer selection after personal render: "
                       << exception.what());
            }
            catch (...) {
                FC_ERR("Cannot restore viewer selection after personal render");
            }
        });

    const auto status = d->personalViewContexts.applyAndRender(actorId, renderer);
    if (status == PersonalViewRenderStatus::ActorNotFound) {
        return std::nullopt;
    }
    return png;
}

void Document::setIsActive(bool active)
{
    d->_isActive = active;
    if (d->_editViewProvider) {
        d->_editViewProvider->setActive(active);
    }
}
bool Document::isActive() const
{
    return d->_isActive;
}

namespace
{
struct SaveEntry
{
    App::Internal::DocumentLifetimeHandle handle;
    App::DocumentIdentity identity;
    std::string name;
    bool mustExecute {false};
};

struct CanonicalPathDocument
{
    App::DocumentIdentity identity;
    QString displayName;
    QString fileName;
};

void reportCanonicalPathUnavailable()
{
    FC_ERR("Cannot check document paths because a document is unavailable");
}

void reportSaveDocumentUnavailable(const char* prefix, const std::string& name)
{
    FC_ERR(prefix << " '" << name << "' because it is no longer available");
}

QString formatCanonicalDocumentName(const App::Document& doc)
{
    if (doc.Label.getStrValue() == doc.getName()) {
        return QString::fromUtf8(doc.getName());
    }
    return QStringLiteral("%1 (%2)").arg(
        QString::fromUtf8(doc.Label.getValue()),
        QString::fromUtf8(doc.getName())
    );
}

bool prepareSaveEntries(const std::vector<std::string>& names, std::vector<SaveEntry>& entries)
{
    const auto handles = App::Internal::DocumentLifetimeHandle::snapshot(App::GetApplication());
    entries.clear();
    entries.reserve(names.size());
    for (const auto& name : names) {
        const auto found = std::find_if(
            handles.begin(),
            handles.end(),
            [&name](const auto& handle) { return handle.name() == name; }
        );
        auto access = found != handles.end() ? found->admit() : nullptr;
        if (!access) {
            reportCanonicalPathUnavailable();
            return false;
        }
        auto* document = access->document();
        entries.push_back(SaveEntry {
            *found,
            access->identity(),
            std::string(document->getName()),
            document->mustExecute()});
    }
    return true;
}

bool checkCanonicalPath(const std::vector<SaveEntry>& selected)
{
    auto isSelected = [&selected](const App::DocumentIdentity& identity) {
        for (const auto& entry : selected) {
            if (entry.identity == identity) {
                return true;
            }
        }
        return false;
    };

    std::map<QString, std::vector<CanonicalPathDocument>> paths;
    bool warn = false;
    for (const auto& handle : App::Internal::DocumentLifetimeHandle::snapshot(App::GetApplication())) {
        auto access = handle.admit();
        if (!access) {
            reportCanonicalPathUnavailable();
            return false;
        }
        auto* doc = access->document();
        const QString fileName = QString::fromUtf8(doc->FileName.getValue());
        if (fileName.isEmpty()) {
            continue;
        }
        const QFileInfo info(fileName);
        QString path = info.canonicalFilePath();
        if (path.isEmpty()) {
            path = QDir::cleanPath(info.absoluteFilePath());
        }
        auto& group = paths[path];
        group.push_back(CanonicalPathDocument {
            access->identity(),
            formatCanonicalDocumentName(*doc),
            fileName});
        if (!warn && group.size() > 1) {
            for (const auto& candidate : group) {
                if (isSelected(candidate.identity)) {
                    warn = true;
                    break;
                }
            }
        }
    }
    if (!warn) {
        return true;
    }

    QString msg;
    QTextStream ts(&msg);
    ts << QObject::tr("Identical physical path detected. It may cause unwanted overwrite of existing document!\n\n")
       << QObject::tr("Are you sure you want to continue?");

    int count = 0;
    for (const auto& [physicalPath, group] : paths) {
        if (group.size() <= 1) {
            continue;
        }
        const CanonicalPathDocument* selectedDoc = nullptr;
        for (const auto& doc : group) {
            if (isSelected(doc.identity)) {
                selectedDoc = &doc;
                break;
            }
        }
        if (!selectedDoc) {
            continue;
        }
        FC_WARN("Physical path: " << physicalPath.toUtf8().constData());
        for (const auto& doc : group) {
            FC_WARN("  Document: " << doc.displayName.toUtf8().constData() << ": "
                                   << doc.fileName.toUtf8().constData());
        }
        if (count == 3) {
            ts << "\n\n" << QObject::tr("Check report view for more…");
        }
        else if (count < 3) {
            ts << "\n\n"
               << QObject::tr("Physical path:") << ' ' << physicalPath << "\n"
               << QObject::tr("Document:") << ' ' << selectedDoc->displayName << "\n  "
               << QObject::tr("Path:") << ' ' << selectedDoc->fileName;
            for (const auto& doc : group) {
                if (doc.identity == selectedDoc->identity) {
                    continue;
                }
                ts << "\n"
                   << QObject::tr("Document:") << ' ' << doc.displayName << "\n  "
                   << QObject::tr("Path:") << ' ' << doc.fileName;
            }
        }
        ++count;
    }
    // The warning may run a nested event loop. All document admissions were
    // released above and only formatted text crosses the dialog.
    paths.clear();
    int ret = QMessageBox::warning(
        getMainWindow(),
        QObject::tr("Identical physical path"),
        msg,
        QMessageBox::Yes,
        QMessageBox::No
    );
    return ret == QMessageBox::Yes;
}

bool saveAsTarget(const SaveEntry& target, Document::PendingLaneCloseKind closeAfter);
}  // namespace

#if defined(FREECAD_DOCUMENTFILEWRITER_TEST_API)
namespace Gui::Test
{
GuiExport bool canonicalPathCheckForTesting(App::Document* document)
{
    std::vector<std::string> names;
    if (document) {
        names.emplace_back(document->getName());
    }
    std::vector<SaveEntry> entries;
    if (!prepareSaveEntries(names, entries)) {
        return false;
    }
    return checkCanonicalPath(entries);
}
}  // namespace Gui::Test
#endif

namespace
{
bool askIfSavingFailedForTarget(const SaveEntry& target, const QString& error)
{
    QPointer<MainWindow> receiver = getMainWindow();
    int ret = QMessageBox::question(
        receiver.data(),
        QObject::tr("Could not save document"),
        QObject::tr(
            "There was an issue trying to save the file. "
            "This may be because some of the parent folders do not exist, "
            "or you do not have sufficient permissions, "
            "or for other reasons. Error details:\n\n\"%1\"\n\n"
            "Would you like to save the file with a different name?"
        )
            .arg(error),
        QMessageBox::Yes,
        QMessageBox::No
    );

    if (ret == QMessageBox::No) {
        // TODO: Understand what exactly is supposed to be returned here
        if (receiver) {
            receiver->showMessage(QObject::tr("Saving aborted"), 2000);
        }
        return false;
    }
    if (ret == QMessageBox::Yes) {
        return saveAsTarget(target, Document::PendingLaneCloseKind::None);
    }
    return false;
}

static bool isOlderVersion(const App::Document* doc)
{
    const char* docVersion = doc->getProgramVersion();
    const bool hasVersionString = !Base::Tools::isNullOrEmpty(docVersion);

    int docMajor = 0;
    int docMinor = 0;
    bool hasVersion = false;
    if (hasVersionString) {
        std::string versionStr(docVersion);
        size_t dotPos = versionStr.find('.');
        if (dotPos != std::string::npos) {
            try {
                docMajor = std::stoi(versionStr.substr(0, dotPos));
                docMinor = std::stoi(versionStr.substr(dotPos + 1));
                hasVersion = true;
            }
            catch (const std::exception&) {
                hasVersion = false;
            }
        }
    }

    auto config = App::Application::Config();
    int currentMajor = 0;
    int currentMinor = 0;
    if (config.contains("BuildVersionMajor") && config.contains("BuildVersionMinor")) {
        currentMajor = std::stoi(config["BuildVersionMajor"]);
        currentMinor = std::stoi(config["BuildVersionMinor"]);
    }
    else {
        return false;
    }

    return !hasVersion || (docMajor < currentMajor)
        || (docMajor == currentMajor && docMinor < currentMinor);
}

}  // namespace

bool Document::askIfSavingFailed(const QString& error)
{
    const std::string targetName = getDocument()->getName();
    std::vector<SaveEntry> targetEntries;
    if (!prepareSaveEntries({targetName}, targetEntries)) {
        return false;
    }
    return askIfSavingFailedForTarget(targetEntries.front(), error);
}

bool Document::warnIfOlderVersion(bool& saveAsHandled)
{
    // Skip warning if no GUI (headless/scripted mode)
    if (!getMainWindow()) {
        return true;
    }

    // Check if version checking is disabled in preferences
    if (App::GetApplication()
            .GetParameterGroupByPath("User parameter:BaseApp/Preferences/Document")
            ->GetBool("DisableVersionCheckOnSave", false)) {
        return true;
    }

    if (isOlderVersion(d->_pcDocument)) {
        const char* docVersion = d->_pcDocument->getProgramVersion();
        const bool hasVersionString = !Base::Tools::isNullOrEmpty(docVersion);

        auto config = App::Application::Config();
        int currentMajor = std::stoi(config["BuildVersionMajor"]);
        int currentMinor = std::stoi(config["BuildVersionMinor"]);

        QMessageBox msgBox(getMainWindow());
        msgBox.setWindowTitle(QObject::tr("File Created with Older FreeCAD Version"));
        msgBox.setIcon(QMessageBox::Warning);
        msgBox.setText(
            QObject::tr(
                "This file was created with %1, but you are using v%2.%3.\n\n"
                "Saving will upgrade the file format. The file may not be readable "
                "by older versions of FreeCAD after saving.\n\n"
                "Use 'Save As…' to preserve the original file."
                "\n"
            )
                .arg(
                    !hasVersionString
                        ? QObject::tr("an unknown older version of FreeCAD")
                        : QObject::tr("FreeCAD version %1").arg(QString::fromUtf8(docVersion))
                )
                .arg(currentMajor)
                .arg(currentMinor)
        );
        QPushButton* saveButton = msgBox.addButton(QObject::tr("Save"), QMessageBox::AcceptRole);
        QPushButton* saveAsButton = msgBox.addButton(QObject::tr("Save As…"), QMessageBox::ActionRole);
        msgBox.addButton(QMessageBox::Cancel);
        msgBox.setDefaultButton(QMessageBox::Cancel);

        QCheckBox dontShowCheckBox(QObject::tr("Do not show this warning again"), &msgBox);
        msgBox.setCheckBox(&dontShowCheckBox);

        int ret = msgBox.exec();

        if (msgBox.clickedButton() == saveButton) {
            if (dontShowCheckBox.isChecked()) {
                App::GetApplication()
                    .GetParameterGroupByPath("User parameter:BaseApp/Preferences/Document")
                    ->SetBool("DisableVersionCheckOnSave", true);
            }
        }
        else if (msgBox.clickedButton() == saveAsButton) {
            saveAsHandled = true;
            return true;
        }

        if (ret == QMessageBox::Cancel) {
            return false;
        }
    }
    return true;
}

/// Save the document
// NOLINTNEXTLINE(readability-function-cognitive-complexity)
bool Document::save()
{
    if (d->_pcDocument->isSaved()) {
        const std::string initiatorName = getDocument()->getName();
        std::vector<SaveEntry> initiatorEntries;
        if (!prepareSaveEntries({initiatorName}, initiatorEntries)) {
            return false;
        }
        const SaveEntry initiator = std::move(initiatorEntries.front());

        // Warn if this document was created with an older FreeCAD version
        bool saveAsHandled = false;
        const bool saveResult = warnIfOlderVersion(saveAsHandled);
        if (!saveResult) {
            return false;
        }
        if (saveAsHandled) {
            if (!initiator.handle.admit(initiator.identity)) {
                reportSaveDocumentUnavailable("Cannot save document", initiator.name);
                return false;
            }
            return saveAs();
        }

        try {
            auto initiatorAccess = initiator.handle.admit(initiator.identity);
            if (!initiatorAccess) {
                reportSaveDocumentUnavailable("Cannot save document", initiator.name);
                return false;
            }
            auto* initiatorDoc = initiatorAccess->document();
            std::vector<App::Document*> docs;
            try {
                docs = initiatorDoc->getDependentDocuments();
                for (auto it = docs.begin(); it != docs.end();) {
                    App::Document* doc = *it;
                    if (doc == initiatorDoc) {
                        ++it;
                        continue;
                    }
                    auto gdoc = Application::Instance->getDocument(doc);
                    if ((gdoc && !gdoc->isModified()) || doc->testStatus(App::Document::PartialDoc)
                        || doc->testStatus(App::Document::TempDoc)) {
                        it = docs.erase(it);
                        continue;
                    }
                    ++it;
                }
            }
            catch (const Base::RuntimeError& e) {
                FC_ERR(e.what());
                docs = {initiatorDoc};
            }

            if (docs.size() == 1 && docs.front() == initiatorDoc && !isModified()
                && !isOlderVersion(initiatorDoc)) {
                return true;
            }

            std::vector<std::string> saveNames;
            saveNames.reserve(docs.size());
            for (auto* doc : docs) {
                saveNames.emplace_back(doc->getName());
            }
            docs.clear();
            initiatorAccess.reset();

            std::vector<SaveEntry> entries;
            if (!prepareSaveEntries(saveNames, entries)) {
                return false;
            }

            bool saveCompleted = true;
            if (entries.size() > 1) {
                int ret = QMessageBox::question(
                    getMainWindow(),
                    QObject::tr("Save dependent files"),
                    QObject::tr(
                        "The file contains external dependencies. "
                        "Do you want to save the dependent files, too?"
                    ),
                    QMessageBox::Yes,
                    QMessageBox::No
                );

                if (ret != QMessageBox::Yes) {
                    entries = {initiator};
                }

                if (!initiator.handle.admit(initiator.identity)) {
                    reportSaveDocumentUnavailable("Cannot save document", initiator.name);
                    return false;
                }

                std::vector<SaveEntry> activeEntries;
                activeEntries.reserve(entries.size());
                for (auto& entry : entries) {
                    auto access = entry.handle.admit(entry.identity);
                    if (!access) {
                        reportSaveDocumentUnavailable("Cannot save document", entry.name);
                        saveCompleted = false;
                        continue;
                    }
                    entry.mustExecute = access->document()->mustExecute();
                    activeEntries.push_back(std::move(entry));
                }
                entries = std::move(activeEntries);
            }

            if (!checkCanonicalPath(entries)) {
                return false;
            }
            // save all documents
            for (const auto& entry : entries) {
                auto access = entry.handle.admit(entry.identity);
                if (!access) {
                    reportSaveDocumentUnavailable("Cannot save document", entry.name);
                    saveCompleted = false;
                    continue;
                }
                auto* doc = access->document();
                if (!prepareDocumentForImmediateSave(*doc, entry.mustExecute)) {
                    saveCompleted = false;
                    continue;
                }

                if (doc->executionLane()) {
                    const auto outcome =
                        submitDocumentKindCommand(*doc, App::DocumentCommandKind::Save);
                    if (outcome.accepted()) {
                        scheduleSaveCommandCompletion(
                            doc->getName(),
                            doc->executionHandle().identity(),
                            outcome.commandId);
                        reportDocumentSaveAdmitted(*doc);
                        // Admission is not completion — callers must not treat save as finished.
                        saveCompleted = false;
                        continue;
                    }
                    std::string saveFailureDiagnostic = outcome.diagnostic;
                    reportDocumentCommandSubmitBlocked(*doc, outcome);
                    access.reset();
                    if (!initiator.handle.admit(initiator.identity)) {
                        return false;
                    }
                    if (!saveFailureDiagnostic.empty()
                        && askIfSavingFailed(QString::fromStdString(saveFailureDiagnostic))) {
                        continue;
                    }
                    saveCompleted = false;
                    continue;
                }

                Gui::WaitCursor wc;
                if (!doc->save()) {
                    saveCompleted = false;
                }
            }
            if (!saveCompleted) {
                return false;
            }
        }
        catch (const Base::FileException& e) {
            e.reportException();
            if (!initiator.handle.admit(initiator.identity)) {
                return false;
            }
            return askIfSavingFailed(QString::fromStdString(e.getTranslatedMessage()));
        }
        catch (const Base::Exception& e) {
            QMessageBox::critical(
                getMainWindow(),
                QObject::tr("Saving document failed"),
                QString::fromLatin1(e.what())
            );
            return false;
        }
        return true;
    }
    else {
        return saveAs();
    }
}

namespace
{
enum class SaveAsExecutionStatus
{
    Saved,
    Pending,
    Failed,
    Unavailable
};

QString saveAsSuggestedName(const App::Document& document)
{
    QString name = QString::fromUtf8(document.FileName.getValue());
    if (name.isEmpty()) {
        name = QString::fromUtf8(document.Label.getValue());
    }
    if (name.endsWith(QStringLiteral(".FCBak"), Qt::CaseInsensitive)) {
        name.chop(QStringLiteral(".FCBak").size());
        if (!name.endsWith(QStringLiteral(".FCStd"), Qt::CaseInsensitive)) {
            name += QStringLiteral(".FCStd");
        }
    }

    return name;
}

QString chooseSaveAsFileName(const QString& name)
{
    QPointer<MainWindow> receiver = getMainWindow();
    if (!receiver) {
        return {};
    }
    receiver->showMessage(QObject::tr("Save document under new filename…"));
    QString exe = qApp->applicationName();
    QString fn = FileDialog::getSaveFileName(
        receiver.data(),
        QObject::tr("Save %1 Document").arg(exe),
        name,
        FileDialog::FilterList {{QObject::tr("%1 document").arg(exe), {"*.FCStd"}}}
    );
    if (fn.isEmpty()) {
        if (receiver) {
            receiver->showMessage(QObject::tr("Saving aborted"), 2000);
        }
        return {};
    }
    return fn;
}

SaveAsExecutionStatus executeSaveAs(const SaveEntry& target,
                                    const QString& fn,
                                    const Document::PendingLaneCloseKind closeAfter)
{
    if (!fn.isEmpty()) {
        const std::string nativePath = fn.toUtf8().constData();
        try {
            auto access = target.handle.admit(target.identity);
            if (!access) {
                reportSaveDocumentUnavailable("Cannot save document", target.name);
                return SaveAsExecutionStatus::Unavailable;
            }
            auto* appDocument = access->document();
            auto* guiDocument = Application::Instance->getDocument(appDocument);
            if (!guiDocument) {
                reportSaveDocumentUnavailable("Cannot save document", target.name);
                return SaveAsExecutionStatus::Unavailable;
            }

            // save as new file name
            Gui::WaitCursor wc;
            if (appDocument->executionLane()) {
                if (documentExecutionLaneBusy(*appDocument)) {
                    App::DocumentCommandSubmitOutcome busy;
                    busy.result = App::DocumentCommandSubmitResult::Busy;
                    busy.diagnostic = "document execution lane is busy";
                    reportDocumentCommandSubmitBlocked(*appDocument, busy);
                    return SaveAsExecutionStatus::Failed;
                }
                const auto outcome = submitDocumentSaveAs(
                    *appDocument, nativePath, true);
                if (!outcome.accepted()) {
                    reportDocumentCommandSubmitBlocked(*appDocument, outcome);
                    return SaveAsExecutionStatus::Failed;
                }
                scheduleSaveCommandCompletion(
                    target.name.c_str(),
                    appDocument->executionHandle().identity(),
                    outcome.commandId);
                reportDocumentSaveAdmitted(*appDocument);
                // Admission is not completion. Record the close to re-issue only
                // after the lane Save As reaches a terminal state (B3 / N2).
                // Do not read FileName here; the lane writes it when the save finishes (N9).
                if (closeAfter != Document::PendingLaneCloseKind::None) {
                    guiDocument->setPendingLaneCloseAfterSave(closeAfter);
                }
                return SaveAsExecutionStatus::Pending;
            }
            const auto saveOutcome =
                appDocument->saveAsWithOutcome(nativePath.c_str(), true);
            if (!saveOutcome.succeeded()) {
                throw Base::RuntimeError(
                    saveOutcome.message.empty()
                        ? "The document could not be saved under the requested path"
                        : saveOutcome.message);
            }
            // App::Document::saveAs() may modify the passed file name
            QFileInfo fi;
            fi.setFile(QString::fromUtf8(appDocument->FileName.getValue()));
            access.reset();
            if (auto* window = getMainWindow()) {
                window->appendRecentFile(fi.filePath());
            }
            return SaveAsExecutionStatus::Saved;
        }
        catch (const Base::FileException& e) {
            e.reportException();
            return askIfSavingFailedForTarget(
                       target,
                       QString::fromUtf8(e.getTranslatedMessage().c_str())
                   )
                ? SaveAsExecutionStatus::Saved
                : SaveAsExecutionStatus::Failed;
        }
        catch (const Base::Exception& e) {
            if (auto* window = getMainWindow()) {
                QMessageBox::critical(
                    window,
                    QObject::tr("Saving document failed"),
                    QString::fromLatin1(e.what())
                );
            }
            return SaveAsExecutionStatus::Failed;
        }
    }
    return SaveAsExecutionStatus::Failed;
}

bool saveAsTarget(const SaveEntry& target, const Document::PendingLaneCloseKind closeAfter)
{
    QString suggestedName;
    {
        auto access = target.handle.admit(target.identity);
        if (!access) {
            reportSaveDocumentUnavailable("Cannot save document", target.name);
            return false;
        }
        suggestedName = saveAsSuggestedName(*access->document());
    }
    const QString fileName = chooseSaveAsFileName(suggestedName);
    return executeSaveAs(target, fileName, closeAfter) == SaveAsExecutionStatus::Saved;
}
}  // namespace

/// Save the document under a new file name
bool Document::saveAs(const PendingLaneCloseKind closeAfter)
{
    const std::string targetName = getDocument()->getName();
    std::vector<SaveEntry> targetEntries;
    if (!prepareSaveEntries({targetName}, targetEntries)) {
        reportSaveDocumentUnavailable("Cannot save document", targetName);
        return false;
    }
    const SaveEntry target = std::move(targetEntries.front());
    return saveAsTarget(target, closeAfter);
}

void Document::saveAll()
{
    std::vector<SaveEntry> entries;
    try {
        const auto docs =
            App::Document::getDependentDocuments(App::GetApplication().getDocuments(), true);
        std::vector<std::string> saveNames;
        saveNames.reserve(docs.size());
        for (auto* doc : docs) {
            if (doc->testStatus(App::Document::PartialDoc)
                || doc->testStatus(App::Document::TempDoc)) {
                continue;
            }
            saveNames.emplace_back(doc->getName());
        }
        if (!prepareSaveEntries(saveNames, entries)) {
            return;
        }
    }
    catch (Base::Exception& e) {
        e.reportException();
        std::vector<std::string> saveNames;
        const auto docs = App::GetApplication().getDocuments();
        saveNames.reserve(docs.size());
        for (auto* doc : docs) {
            if (doc->testStatus(App::Document::PartialDoc)
                || doc->testStatus(App::Document::TempDoc)) {
                continue;
            }
            saveNames.emplace_back(doc->getName());
        }
        if (!prepareSaveEntries(saveNames, entries)) {
            return;
        }
        int ret = QMessageBox::critical(
            getMainWindow(),
            QObject::tr("Failed to save document"),
            QObject::tr("Documents contains cyclic dependencies. Do you still want to save them?"),
            QMessageBox::Yes,
            QMessageBox::No
        );
        if (ret != QMessageBox::Yes) {
            return;
        }
    }

    if (!checkCanonicalPath(entries)) {
        return;
    }

    unsigned skippedSaves = 0;
    for (auto& entry : entries) {
        try {
            auto access = entry.handle.admit(entry.identity);
            if (access && access->document()->isSaved()) {
                // A saved document without changes needs no new file.
                const auto* doc = access->document();
                const auto* gdoc = Application::Instance->getDocument(doc);
                if (gdoc && !gdoc->isModified() && !isOlderVersion(doc)) {
                    continue;
                }
            }
            if (!access) {
                ++skippedSaves;
                reportSaveDocumentUnavailable("Save All did not write document", entry.name);
                continue;
            }
            auto* doc = access->document();
            if (!Application::Instance->getDocument(doc)) {
                continue;
            }
            // A dialog may have changed model state (for example by closing a
            // cyclic dependency), so refresh the flag before choosing a save path.
            entry.mustExecute = doc->mustExecute();
            if (!doc->isSaved()) {
                const QString suggestedName = saveAsSuggestedName(*doc);
                access.reset();
                const QString fileName = chooseSaveAsFileName(suggestedName);
                const auto outcome = executeSaveAs(
                    entry,
                    fileName,
                    PendingLaneCloseKind::None
                );
                if (outcome == SaveAsExecutionStatus::Failed) {
                    break;
                }
                if (outcome == SaveAsExecutionStatus::Unavailable) {
                    ++skippedSaves;
                    continue;
                }
                continue;
            }
            if (!prepareDocumentForImmediateSave(*doc, entry.mustExecute)) {
                ++skippedSaves;
                FC_ERR("Save All did not write document '"
                       << doc->getName()
                       << "' because model work is still running or recompute was deferred");
                continue;
            }
            if (doc->executionLane()) {
                const auto outcome =
                    submitDocumentKindCommand(*doc, App::DocumentCommandKind::Save);
                if (!outcome.accepted()) {
                    ++skippedSaves;
                    reportDocumentCommandSubmitBlocked(*doc, outcome);
                    FC_ERR("Save All did not write document '"
                           << doc->getName()
                           << "'"
                           << (outcome.diagnostic.empty()
                                   ? " because the document execution lane rejected or deferred save"
                                   : (": " + outcome.diagnostic)));
                    continue;
                }
                scheduleSaveCommandCompletion(
                    doc->getName(),
                    doc->executionHandle().identity(),
                    outcome.commandId);
                reportDocumentSaveAdmitted(*doc);
                continue;
            }

            Gui::WaitCursor wc;
            if (!doc->save()) {
                ++skippedSaves;
                FC_ERR("Save All did not write document '" << doc->getName() << "'");
            }
        }
        catch (const Base::Exception& e) {
            QMessageBox::critical(
                getMainWindow(),
                QObject::tr("Failed to save document")
                    + QStringLiteral(": %1").arg(QString::fromStdString(entry.name)),
                QString::fromUtf8(e.what())
            );
            break;
        }
    }

    if (skippedSaves > 0) {
        const auto message = QObject::tr(
            "%1 document(s) were not saved because model work is still running. "
            "Retry Save All when recompute finishes.")
            .arg(QString::number(skippedSaves));
        if (auto* window = getMainWindow()) {
            window->showMessage(message, 5000);
        }
    }
}

/// Save a copy of the document under a new file name
bool Document::saveCopy()
{
    getMainWindow()->showMessage(QObject::tr("Save a copy of the document under new filename…"));

    QString exe = qApp->applicationName();
    QString name = QString::fromUtf8(getDocument()->FileName.getValue());
    if (name.endsWith(QStringLiteral(".FCBak"), Qt::CaseInsensitive)) {
        name.chop(QStringLiteral(".FCBak").size());
        if (!name.endsWith(QStringLiteral(".FCStd"), Qt::CaseInsensitive)) {
            name += QStringLiteral(".FCStd");
        }
    }
    QString fn = FileDialog::getSaveFileName(
        getMainWindow(),
        QObject::tr("Save %1 Document").arg(exe),
        name,
        FileDialog::FilterList {{QObject::tr("%1 document").arg(exe), {"*.FCStd"}}}
    );
    if (!fn.isEmpty()) {
        const char* DocName = App::GetApplication().getDocumentName(getDocument());

        // save as new file name
        Gui::WaitCursor wc;
        std::string pyfn = Base::Tools::escapeEncodeFilename(fn.toUtf8().constData());
        Command::doCommand(
            Command::Doc,
            "App.getDocument(\"%s\").saveCopy(\"%s\")",
            DocName,
            pyfn.c_str()
        );

        return true;
    }
    else {
        getMainWindow()->showMessage(QObject::tr("Saving aborted"), 2000);
        return false;
    }
}

unsigned int Document::getMemSize() const
{
    unsigned int size = 0;

    // size of the view providers in the document

    for (const auto& vp : d->_ViewProviderMap) {
        size += vp.second->getMemSize();
    }
    return size;
}

/**
 * Adds a separate XML file to the projects file that contains information about the view providers.
 */
void Document::Save(Base::Writer& writer) const
{
    // It's only possible to add extra information if force of XML is disabled
    if (!writer.isForceXML()) {
        writer.addFile("GuiDocument.xml", this);

        ParameterGrp::handle hGrp = App::GetApplication().GetParameterGroupByPath(
            "User parameter:BaseApp/Preferences/Document"
        );
        const bool saveThumbnail = hGrp->GetBool("SaveThumbnail", true);
        const auto* qAppInstance = qobject_cast<QApplication*>(QCoreApplication::instance());
        const bool onGuiThread =
            qAppInstance && QThread::currentThread() == qAppInstance->thread();
        if (saveThumbnail && onGuiThread) {
            int size = hGrp->GetInt("ThumbnailSize", 256);
            size = std::clamp<int>(size, 64, 512);
            View3DInventorViewer* view = nullptr;
            if (auto* active = freecad_cast<View3DInventor*>(getActiveView())) {
                view = active->getViewer();
            }
            else {
                for (const auto& it : getMDIViews()) {
                    if (auto* candidate = freecad_cast<View3DInventor*>(it)) {
                        view = candidate->getViewer();
                        break;
                    }
                }
            }

            d->thumb.setFileName(d->_pcDocument->FileName.getValue());
            d->thumb.setSize(size);
            d->thumb.setViewer(view);
            // Serialization may finish on a worker thread; render now.
            d->thumb.capture();
            d->thumb.Save(writer);
        }
    }
}

/**
 * Loads a separate XML file from the projects file with information about the view providers.
 */
void Document::Restore(Base::XMLReader& reader)
{
    d->_restoredGuiDocument = false;
    reader.addFile("GuiDocument.xml", this);

    // hide all elements to avoid to update the 3d view when loading data files
    // RestoreDocFile then restores the visibility status again
    std::map<const App::DocumentObject*, ViewProviderDocumentObject*>::iterator it;
    for (const auto& vp : d->_ViewProviderMap) {
        vp.second->startRestoring();
        vp.second->setStatus(Gui::isRestoring, true);
    }
}

/**
 * Restores the properties of the view providers.
 */
void Document::RestoreDocFile(Base::Reader& reader)
{
    d->_restoredGuiDocument = true;

    // GuiDocument.xml retains the legacy local-human camera/tree defaults for
    // file compatibility. Actor-scoped PersonalViewContext values are never
    // restored from the shared document and remain transient.
    // We must create an XML parser to read from the input stream
    std::shared_ptr<Base::XMLReader> localreader
        = std::make_shared<Base::XMLReader>("GuiDocument.xml", reader);
    localreader->FileVersion = reader.getFileVersion();

    localreader->readElement("Document");
    long scheme = localreader->getAttribute<long>("SchemaVersion");
    localreader->DocumentSchema = scheme;
    localreader->ProgramVersion = d->_pcDocument->getProgramVersion();

    bool hasExpansion = localreader->hasAttribute("HasExpansion");
    if (hasExpansion) {
        auto tree = TreeWidget::instance();
        if (tree) {
            auto docItem = tree->getDocumentItem(this);
            if (docItem) {
                docItem->Restore(*localreader);
            }
        }
    }

    // At this stage all the document objects and their associated view providers exist.
    // Now we must restore the properties of the view providers only.
    //
    // SchemeVersion "1"
    if (scheme == 1) {
        // read the viewproviders itself
        localreader->readElement("ViewProviderData");
        int Cnt = localreader->getAttribute<long>("Count");
        for (int i = 0; i < Cnt; i++) {
            localreader->readElement("ViewProvider");
            std::string name = localreader->getAttribute<const char*>("name");

            bool expanded = false;
            if (!hasExpansion && localreader->hasAttribute("expanded")) {
                const char* attr = localreader->getAttribute<const char*>("expanded");
                if (strcmp(attr, "1") == 0) {
                    expanded = true;
                }
            }

            int treeRank = -1;
            if (localreader->hasAttribute("treeRank")) {
                treeRank = localreader->getAttribute<int>("treeRank");
            }

            auto pObj = freecad_cast<ViewProviderDocumentObject*>(getViewProviderByName(name.c_str()));
            // check if this feature has been registered
            if (pObj) {
                pObj->Restore(*localreader);
            }

            if (pObj && treeRank >= 0) {
                pObj->setTreeRank(treeRank);
            }

            if (pObj && expanded) {
                this->signalExpandObject(*pObj, TreeItemMode::ExpandItem, 0, 0);
            }
            localreader->readEndElement("ViewProvider");
        }
        localreader->readEndElement("ViewProviderData");

        // read camera settings
        localreader->readElement("Camera");
        const char* ppReturn = localreader->getAttribute<const char*>("settings");
        cameraSettings.clear();
        if (!Base::Tools::isNullOrEmpty(ppReturn)) {
            saveCameraSettings(ppReturn);
            try {
                for (const auto& it : getMDIViews()) {
                    if (auto* viewCamera = freecad_cast<MDIViewWithCamera*>(it)) {
                        viewCamera->setCamera(cameraSettings.c_str());
                    }
                }
            }
            catch (const Base::Exception& e) {
                Base::Console().error("{}\n", e.what());
            }
        }
    }

    reader.initLocalReader(localreader);

    slotFileChangeStateChanged(*d->_pcDocument);
}

void Document::slotStartRestoreDocument(const App::Document& doc)
{
    if (d->_pcDocument != &doc) {
        return;
    }
    // disable this signal while loading a document
    d->connectActObjectBlocker.block();
}

void Document::slotFinishRestoreObject(const App::DocumentObject& obj)
{
    auto vpd = freecad_cast<ViewProviderDocumentObject*>(getViewProvider(&obj));
    if (vpd) {
        vpd->setStatus(Gui::isRestoring, false);
        vpd->finishRestoring();
        if (!vpd->canAddToSceneGraph()) {
            toggleInSceneGraph(vpd);
        }
    }
}

void Document::slotFinishRestoreDocument(const App::Document& doc)
{
    if (d->_pcDocument != &doc) {
        return;
    }
    d->connectActObjectBlocker.unblock();
    App::DocumentObject* act = doc.getActiveObject();
    if (act) {
        ViewProvider* viewProvider = getViewProvider(act);
        if (viewProvider && viewProvider->isDerivedFrom<ViewProviderDocumentObject>()) {
            signalActivatedObject(*(static_cast<ViewProviderDocumentObject*>(viewProvider)));
        }
    }

    if (!d->_restoredGuiDocument) {
        const auto fitViewsWithoutGuiDocument = [](Gui::Document& guiDocument) {
            for (auto* mdiView : guiDocument.getMDIViews()) {
                if (auto* view3D = freecad_cast<View3DInventor*>(mdiView)) {
                    view3D->viewAll();
                    return;
                }
            }
        };
        fitViewsWithoutGuiDocument(*this);
        const std::string documentName = doc.getName();
        const auto fitAfterLivePresentation = [documentName](const auto& self) {
            if (!Gui::Application::Instance) {
                return;
            }
            auto* guiDocument = Gui::Application::Instance->getDocument(documentName.c_str());
            if (!guiDocument) {
                return;
            }
            guiDocument->scheduleLivePresentationCatchUp();
            if (!guiDocument->applyQueuedLivePresentation()) {
                Gui::schedulePassiveGuiRefresh([self]() { self(self); });
                return;
            }
            for (auto* mdiView : guiDocument->getMDIViews()) {
                if (auto* view3D = freecad_cast<View3DInventor*>(mdiView)) {
                    view3D->viewAll();
                    return;
                }
            }
        };
        Gui::schedulePassiveGuiRefresh([fitAfterLivePresentation]() {
            fitAfterLivePresentation(fitAfterLivePresentation);
        });
    }

    // Loading establishes the durable presentation baseline for this document
    // epoch.  Subsequent ViewProvider publications are dirty until a save
    // advances this marker again.
    syncSharedPresentationIdentity();
    const auto restoredPresentation =
        d->sharedPresentationRevisions.capturePersistence();
    const auto persisted = d->sharedPresentationRevisions.markPersisted(
        restoredPresentation, SharedPresentationSaveDisposition::Succeeded);
    if (persisted != SharedPresentationPersistStatus::Marked) {
        d->sharedPresentationRevisions.markInconsistentAfterUnpublishedMutation();
        FC_ERR("Cannot establish shared-presentation persisted marker after restore");
    }

    const std::string documentName = doc.getName();
    Gui::scheduleGuiSingleShot(0, [documentName]() {
        if (!Gui::Application::Instance || !Gui::getMainWindow()) {
            return;
        }
        auto* guiDocument = Gui::Application::Instance->getDocument(documentName.c_str());
        if (!guiDocument || guiDocument->getMDIViews().empty()) {
            return;
        }
        WindowLayout::restore(*guiDocument);
    });
}

void Document::slotShowHidden(const App::Document& doc)
{
    if (d->_pcDocument != &doc) {
        return;
    }

    Application::Instance->signalShowHidden(*this);
}

/**
 * Saves the properties of the view providers.
 */
void Document::SaveDocFile(Base::Writer& writer) const
{
    // Writer::writeFiles() calls persistence objects directly on the document
    // owner thread, bypassing the GUI-thread signal that registered this file.
    // Tree items, ViewProviders and cameras must be read on the GUI thread.
    // Wait for serialization to finish before the writer advances or is destroyed.
    if (!App::MainThreadSignalConfig::isMainThread()) {
        // Python view providers may need the GIL on the GUI thread.
        std::optional<Base::PyGILStateRelease> release;
        if (Py_IsInitialized() && PyGILState_Check()) {
            release.emplace();
        }
        App::MainThreadSignalConfig::invoke([this, &writer] { SaveDocFile(writer); }, true);
        return;
    }

    syncSharedPresentationIdentity();
    d->pendingPresentationSave = d->sharedPresentationRevisions.capturePersistence();

    // Persist ViewProvider presentation as before, but never serialize the
    // actor-scoped PersonalViewContext store or let it affect modified state.
    writer.Stream() << "<?xml version='1.0' encoding='utf-8'?>" << std::endl
                    << "<!--" << std::endl
                    << " FreeCAD Document, see https://www.freecad.org for more information…"
                    << std::endl
                    << "-->" << std::endl;

    writer.Stream() << "<Document SchemaVersion=\"1\"";

    writer.incInd();

    auto tree = TreeWidget::instance();
    bool hasExpansion = false;
    if (tree) {
        auto docItem = tree->getDocumentItem(this);
        if (docItem) {
            hasExpansion = true;
            writer.Stream() << " HasExpansion=\"1\">" << std::endl;
            docItem->Save(writer);
        }
    }
    if (!hasExpansion) {
        writer.Stream() << ">" << std::endl;
    }

    // writing the view provider names itself
    writer.Stream() << writer.ind() << "<ViewProviderData Count=\"" << d->_ViewProviderMap.size()
                    << "\">" << std::endl;

    bool xml = writer.isForceXML();
    // writer.setForceXML(true);
    writer.incInd();  // indentation for 'ViewProvider name'
    for (const auto& it : d->_ViewProviderMap) {
        const App::DocumentObject* doc = it.first;
        ViewProviderDocumentObject* obj = it.second;
        writer.Stream() << writer.ind() << "<ViewProvider name=\"" << doc->getNameInDocument() << "\""
                        << " expanded=\"" << (doc->testStatus(App::Expand) ? 1 : 0) << "\""
                        << " treeRank=\"" << obj->getTreeRank() << "\"";
        if (obj->hasExtensions()) {
            writer.Stream() << " Extensions=\"True\"";
        }

        writer.Stream() << ">" << std::endl;
        obj->Save(writer);
        writer.Stream() << writer.ind() << "</ViewProvider>" << std::endl;
    }
    writer.setForceXML(xml);

    writer.decInd();  // indentation for 'ViewProvider name'
    writer.Stream() << writer.ind() << "</ViewProviderData>" << std::endl;
    writer.decInd();  // indentation for 'ViewProviderData Count'

    // Transient presentations supply a GUI-only baseline for serialization.
    // Never swap the displayed camera around save: failed saves have no finish hook.
    const auto persistentCamera = [](MDIViewWithCamera* view) -> std::string {
        if (auto* inventor = freecad_cast<View3DInventor*>(view)) {
            const auto baseline = inventor->getViewer()->property("_FreeCAD_TransientCameraBaseline");
            if (baseline.isValid()) {
                return baseline.toString().toStdString();
            }
        }
        return view->getCamera();
    };
    // Save the active view belonging to this document, with a deterministic fallback.
    bool cameraSaved = false;
    if (auto* activeCamera = freecad_cast<MDIViewWithCamera*>(getActiveView())) {
        cameraSaved = saveCameraSettings(persistentCamera(activeCamera).c_str());
    }
    if (!cameraSaved) {
        for (const auto& it : getMDIViews()) {
            if (auto* viewCamera = freecad_cast<MDIViewWithCamera*>(it)) {
                if (saveCameraSettings(persistentCamera(viewCamera).c_str())) {
                    break;
                }
            }
        }
    }

    writer.incInd();  // indentation for camera settings
    writer.Stream() << writer.ind() << "<Camera settings=\"" << encodeAttribute(getCameraSettings())
                    << "\"/>\n";
    writer.decInd();  // indentation for camera settings

    writer.Stream() << "</Document>" << std::endl;
}

void Document::exportObjects(const std::vector<App::DocumentObject*>& obj, Base::Writer& writer)
{
    writer.Stream() << "<?xml version='1.0' encoding='utf-8'?>" << std::endl;
    writer.Stream() << "<Document SchemaVersion=\"1\">" << std::endl;

    std::map<const App::DocumentObject*, ViewProvider*> views;
    for (const auto& it : obj) {
        Document* doc = Application::Instance->getDocument(it->getDocument());
        if (doc) {
            ViewProvider* vp = doc->getViewProvider(it);
            if (vp) {
                views[it] = vp;
            }
        }
    }

    // writing the view provider names itself
    writer.incInd();  // indentation for 'ViewProviderData Count'
    writer.Stream() << writer.ind() << "<ViewProviderData Count=\"" << views.size() << "\">"
                    << std::endl;

    bool xml = writer.isForceXML();
    // writer.setForceXML(true);
    writer.incInd();  // indentation for 'ViewProvider name'
    std::map<const App::DocumentObject*, ViewProvider*>::const_iterator jt;
    for (jt = views.begin(); jt != views.end(); ++jt) {
        const App::DocumentObject* doc = jt->first;
        ViewProvider* vp = jt->second;
        writer.Stream() << writer.ind() << "<ViewProvider name=\"" << doc->getExportName() << "\" "
                        << "expanded=\"" << (doc->testStatus(App::Expand) ? 1 : 0) << "\"";
        if (vp->hasExtensions()) {
            writer.Stream() << " Extensions=\"True\"";
        }

        writer.Stream() << ">" << std::endl;
        vp->Save(writer);
        writer.Stream() << writer.ind() << "</ViewProvider>" << std::endl;
    }
    writer.setForceXML(xml);

    writer.decInd();  // indentation for 'ViewProvider name'
    writer.Stream() << writer.ind() << "</ViewProviderData>" << std::endl;
    writer.decInd();  // indentation for 'ViewProviderData Count'
    writer.incInd();  // indentation for camera settings
    writer.Stream() << writer.ind() << "<Camera settings=\"\"/>" << std::endl;
    writer.decInd();  // indentation for camera settings
    writer.Stream() << "</Document>" << std::endl;
}

void Document::importObjects(
    const std::vector<App::DocumentObject*>& obj,
    Base::Reader& reader,
    const std::map<std::string, std::string>& nameMapping
)
{
    // We must create an XML parser to read from the input stream
    std::shared_ptr<Base::XMLReader> localreader
        = std::make_shared<Base::XMLReader>("GuiDocument.xml", reader);
    localreader->readElement("Document");
    long scheme = localreader->getAttribute<long>("SchemaVersion");

    // At this stage all the document objects and their associated view providers exist.
    // Now we must restore the properties of the view providers only.
    //
    // SchemeVersion "1"
    if (scheme == 1) {
        // read the viewproviders itself
        localreader->readElement("ViewProviderData");
        int Cnt = localreader->getAttribute<long>("Count");
        auto it = obj.begin();
        for (int i = 0; i < Cnt && it != obj.end(); ++i, ++it) {
            // The stored name usually doesn't match with the current name anymore
            // thus we try to match by type. This should work because the order of
            // objects should not have changed
            localreader->readElement("ViewProvider");
            std::string name = localreader->getAttribute<const char*>("name");
            auto jt = nameMapping.find(name);
            if (jt != nameMapping.end()) {
                name = jt->second;
            }
            bool expanded = false;
            if (localreader->hasAttribute("expanded")) {
                const char* attr = localreader->getAttribute<const char*>("expanded");
                if (strcmp(attr, "1") == 0) {
                    expanded = true;
                }
            }
            Gui::ViewProvider* pObj = this->getViewProviderByName(name.c_str());
            if (pObj) {
                pObj->setStatus(Gui::isRestoring, true);
                auto vpd = freecad_cast<ViewProviderDocumentObject*>(pObj);
                if (vpd) {
                    vpd->startRestoring();
                }
                pObj->Restore(*localreader);
                if (expanded && vpd) {
                    this->signalExpandObject(*vpd, TreeItemMode::ExpandItem, 0, 0);
                }
            }
            localreader->readEndElement("ViewProvider");
            if (it == obj.end()) {
                break;
            }
        }
        localreader->readEndElement("ViewProviderData");
    }

    localreader->readEndElement("Document");

    // In the file GuiDocument.xml new data files might be added
    if (localreader->hasFilenames()) {
        reader.initLocalReader(localreader);
    }
}

void Document::slotFinishImportObjects(const std::vector<App::DocumentObject*>& objs)
{
    (void)objs;
    // finishRestoring() is now triggered by signalFinishRestoreObject
    //
    // for(auto obj : objs) {
    //     auto vp = getViewProvider(obj);
    //     if(!vp) continue;
    //     vp->setStatus(Gui::isRestoring,false);
    //     auto vpd = freecad_cast<ViewProviderDocumentObject*>(vp);
    //     if(vpd) vpd->finishRestoring();
    // }
}

void Document::addRootObjectsToGroup(
    const std::vector<App::DocumentObject*>& obj,
    App::DocumentObjectGroup* grp
)
{
    std::map<App::DocumentObject*, bool> rootMap;
    for (const auto it : obj) {
        rootMap[it] = true;
    }
    // get the view providers and check which objects are children
    for (const auto it : obj) {
        Gui::ViewProvider* vp = getViewProvider(it);
        if (vp) {
            std::vector<App::DocumentObject*> child = vp->claimChildren();
            for (const auto& jt : child) {
                auto kt = rootMap.find(jt);
                if (kt != rootMap.end()) {
                    kt->second = false;
                }
            }
        }
    }

    // all objects that are not children of other objects can be added to the group
    for (const auto& it : rootMap) {
        if (it.second) {
            grp->addObject(it.first);
        }
    }
}

MDIView* Document::createView(const Base::Type& typeId, CreateViewMode mode)
{
    if (!typeId.isDerivedFrom(MDIView::getClassTypeId())) {
        return nullptr;
    }

    std::list<MDIView*> theViews = this->getMDIViewsOfType(typeId);
    if (typeId == View3DInventor::getClassTypeId()) {

        QOpenGLWidget* shareWidget = nullptr;
        // VBO rendering doesn't work correctly when we don't share the OpenGL widgets
        if (!theViews.empty()) {
            auto firstView = static_cast<View3DInventor*>(theViews.front());
            shareWidget = qobject_cast<QOpenGLWidget*>(firstView->getViewer()->getGLWidget());

            const std::string& camera = firstView->getCamera();
            saveCameraSettings(camera.c_str());
        }

        auto view3D = new View3DInventor(this, getMainWindow(), shareWidget);
        if (!theViews.empty()) {
            auto firstView = static_cast<View3DInventor*>(theViews.front());
            std::string overrideMode = firstView->getViewer()->getOverrideMode();
            view3D->getViewer()->setOverrideMode(overrideMode);
        }

        // attach the viewproviders. we need to make sure that we only attach the toplevel ones
        // and not viewproviders which are claimed by other providers. To ensure this we first
        // add all providers and then remove the ones already claimed

        std::vector<App::DocumentObject*> child_vps;
        for (const auto& vp : d->_ViewProviderMap) {
            view3D->getViewer()->addViewProvider(vp.second);
            std::vector<App::DocumentObject*> children = vp.second->claimChildren3D();
            child_vps.insert(child_vps.end(), children.begin(), children.end());
        }

        for (const auto& va : d->_ViewProviderMapAnnotation) {
            view3D->getViewer()->addViewProvider(va.second);
            std::vector<App::DocumentObject*> children = va.second->claimChildren3D();
            child_vps.insert(child_vps.end(), children.begin(), children.end());
        }

        for (App::DocumentObject* obj : child_vps) {
            view3D->getViewer()->removeViewProvider(getViewProvider(obj));
        }

        // When cloning the view, don't increment the window counter as the old view will be deleted
        // shortly after.
        if (mode != CreateViewMode::Clone) {
            const char* name = getDocument()->Label.getValue();
            QString title
                = QStringLiteral("%1 : %2[*]").arg(QString::fromUtf8(name)).arg(d->_iWinCount++);

            view3D->setWindowTitle(title);
        }

        view3D->setWindowModified(this->isModified());
        view3D->resize(400, 300);

        if (!cameraSettings.empty()) {
            view3D->setCamera(cameraSettings.c_str());
        }

        // When cloning the view, don't add the view to the main window. The whole purpose of the
        // workaround using cloned views is that the view can be shown in undocked/fullscreen mode
        // without having been docked before.
        if (mode != CreateViewMode::Clone) {
            getMainWindow()->addWindow(view3D);
            getDocument()->setStatus(App::Document::HiddenDoc, false);
        }

        view3D->getViewer()->redraw();
        return view3D;
    }
    return nullptr;
}

const char* Document::getCameraSettings() const
{
    return cameraSettings.c_str();
}

bool Document::saveCameraSettings(const char* settings) const
{
    if (!settings) {
        return false;
    }

    // skip starting comment lines
    bool skipping = false;
    char c = *settings;
    for (; c; c = *(++settings)) {
        if (skipping) {
            if (c == '\n') {
                skipping = false;
            }
        }
        else if (c == '#') {
            skipping = true;
        }
        else if (!std::isspace(c)) {
            break;
        }
    }

    if (!c) {
        return false;
    }

    cameraSettings = settings;
    return true;
}

void Document::attachView(Gui::BaseView* pcView, bool bPassiv)
{
    if (!bPassiv) {
        d->baseViews.push_back(pcView);
    }
    else {
        d->passiveViews.push_back(pcView);
    }
}

void Document::detachView(Gui::BaseView* pcView, bool bPassiv)
{
    if (bPassiv) {
        if (find(d->passiveViews.begin(), d->passiveViews.end(), pcView) != d->passiveViews.end()) {
            d->passiveViews.remove(pcView);
        }
    }
    else {
        if (find(d->baseViews.begin(), d->baseViews.end(), pcView) != d->baseViews.end()) {
            d->baseViews.remove(pcView);
        }

        // last view?
        if (d->baseViews.empty()) {
            // decouple a passive view
            std::list<Gui::BaseView*>::iterator it = d->passiveViews.begin();
            while (it != d->passiveViews.end()) {
                (*it)->setDocument(nullptr);
                it = d->passiveViews.begin();
            }

            // is already closing the document, and is not linked by other documents
            if (!d->_isClosing && App::PropertyXLink::getDocumentInList(getDocument()).empty()) {
                d->_pcAppWnd->onLastWindowClosed(this);
            }
        }
    }
}

void Document::onUpdate()
{
#ifdef FC_LOGUPDATECHAIN
    Base::Console().log("Acti: Gui::Document::onUpdate()");
#endif

    for (auto* v : d->baseViews) {
        v->onUpdate();
    }

    for (auto* v : d->passiveViews) {
        v->onUpdate();
    }
}

void Document::onRelabel()
{
#ifdef FC_LOGUPDATECHAIN
    Base::Console().log("Acti: Gui::Document::onRelabel()");
#endif

    for (auto* v : d->baseViews) {
        v->onRelabel(this);
    }

    for (auto* v : d->passiveViews) {
        v->onRelabel(this);
    }

    d->connectChangeDocumentBlocker.unblock();
    d->appliedIdentityFileName = d->_pcDocument->FileName.getStrValue();
    d->appliedIdentityLabel = d->_pcDocument->Label.getStrValue();
}

bool Document::isLastView()
{
    if (d->baseViews.size() <= 1) {
        return true;
    }
    return false;
}

/**
 *  This method checks if the document can be closed. It checks on
 *  the save state of the document and is able to abort the closing.
 */
bool Document::canClose(bool checkModify, bool checkLink)
{
    if (d->_isClosing) {
        return true;
    }
    if (!getDocument()->isClosable()) {
        QMessageBox::warning(
            getActiveView(),
            QObject::tr("Document not closable"),
            QObject::tr("The document is not closable for the moment.")
        );
        return false;
    }
    // else if (!Gui::Control().isAllowedAlterDocument()) {
    //     std::string name = Gui::Control().activeDialog()->getDocumentName();
    //     if (name == this->getDocument()->getName()) {
    //         QMessageBox::warning(getActiveView(),
    //             QObject::tr("Document not closable"),
    //             QObject::tr("The document is in editing mode and thus cannot be closed for the
    //             moment.\n"
    //                         "You either have to finish or cancel the editing in the task panel."));
    //         Gui::TaskView::TaskDialog* dlg = Gui::Control().activeDialog();
    //         if (dlg) Gui::Control().showDialog(dlg);
    //         return false;
    //     }
    // }

    if (checkLink && !App::PropertyXLink::getDocumentInList(getDocument()).empty()) {
        return true;
    }

    if (skipsSaveOnClose() || getDocument()->testStatus(App::Document::TempDoc)) {
        return true;
    }

    if (d->_suppressSavePrompt) {
        d->_suppressSavePrompt = false;
        checkModify = false;
    }

    bool ok = true;
    if (checkModify && isModified() && !getDocument()->testStatus(App::Document::PartialDoc)) {
        int res = getMainWindow()->confirmSave(getDocument(), getActiveView());
        switch (res) {
            case MainWindow::ConfirmSaveResult::Cancel:
                ok = false;
                break;
            case MainWindow::ConfirmSaveResult::SaveAll:
            case MainWindow::ConfirmSaveResult::Save:
                // B3: if the document has no file name yet, run Save As on the GUI
                // thread before attempting any lane-level save.
                if (!getDocument()->isSaved()) {
                    // B3: Save As is itself the lane write for an unnamed document.
                    // A pending flag means the close continues when that Save As finishes.
                    saveAs(PendingLaneCloseKind::Document);
                    if (isPendingLaneClose()) {
                        ok = false;
                        break;
                    }
                    if (!getDocument()->isSaved()) {
                        ok = false;  // User cancelled Save As, or the lane rejected it
                        break;
                    }
                    break;
                }
                if (getDocument()->executionLane()) {
                    // Submit save asynchronously. Completion re-issues this document
                    // close, not an application quit (N2).
                    const auto outcome = submitDocumentKindCommand(
                        *getDocument(), App::DocumentCommandKind::Save);
                    if (outcome.accepted()) {
                        scheduleSaveCommandCompletion(
                            getDocument()->getName(),
                            getDocument()->executionHandle().identity(),
                            outcome.commandId);
                        setPendingLaneCloseAfterSave(PendingLaneCloseKind::Document);
                        ok = false;  // Close deferred; completion will retry this document
                    }
                    else {
                        reportDocumentCommandSubmitBlocked(*getDocument(), outcome);
                        ok = false;  // Lane rejected; cannot close yet
                    }
                }
                else {
                    ok = save();
                    if (!ok) {
                        const QString docName =
                            QString::fromStdString(getDocument()->Label.getStrValue());
                        const QString text =
                            (!docName.isEmpty()
                                 ? QObject::tr(
                                       "Failed to save document '%1'. Would you like to "
                                       "cancel the closure?")
                                       .arg(docName)
                                 : QObject::tr(
                                       "Document saving failed. Would you like to cancel "
                                       "the closure?"));
                        QMessageBox box(
                            QMessageBox::Warning,
                            QObject::tr("Unable to save document"),
                            text,
                            QMessageBox::Discard | QMessageBox::Cancel,
                            getActiveView());
                        box.setDefaultButton(QMessageBox::Cancel);
                        box.setEscapeButton(QMessageBox::Cancel);
                        if (auto* discard = box.button(QMessageBox::Discard)) {
                            discard->setText(QObject::tr("Close Without Saving"));
                        }
                        const int ret = box.exec();
                        if (ret == QMessageBox::Discard) {
                            ok = true;
                        }
                    }
                }
                break;
            case MainWindow::ConfirmSaveResult::DiscardAll:
            case MainWindow::ConfirmSaveResult::Discard:
                ok = true;
                break;
        }
    }

    if (ok) {
        // If a task dialog is open that doesn't allow other commands to modify
        // the document it must be closed by resetting the edit mode of the
        // corresponding view provider.
        if (!Gui::Control().isAllowedAlterDocument(getDocument())) {
            std::string name = Gui::Control().activeDialog(getDocument())->getDocumentName();
            if (name == this->getDocument()->getName()) {
                // getInEdit() only checks if the currently active MDI view is
                // a 3D view and that it is in edit mode. However, when closing a
                // document then the edit mode must be reset independent of the
                // active view.
                if (d->_editViewProvider) {
                    this->_resetEdit();
                }
            }
        }
    }

    return ok;
}

std::list<MDIView*> Document::getMDIViews(bool includePassive) const
{
    std::list<MDIView*> views;
    for (auto* v : d->baseViews) {
        auto view = dynamic_cast<MDIView*>(v);
        if (view) {
            views.push_back(view);
        }
    }

    if (includePassive) {
        for (auto* v : d->passiveViews) {
            auto view = dynamic_cast<MDIView*>(v);
            if (view) {
                views.push_back(view);
            }
        }
    }

    return views;
}

std::list<MDIView*> Document::getMDIViewsOfType(const Base::Type& typeId, bool includePassive) const
{
    std::list<MDIView*> views;
    for (auto* v : d->baseViews) {
        auto view = dynamic_cast<MDIView*>(v);
        if (view && view->isDerivedFrom(typeId)) {
            views.push_back(view);
        }
    }

    if (includePassive) {
        for (auto* v : d->passiveViews) {
            auto view = dynamic_cast<MDIView*>(v);
            if (view && view->isDerivedFrom(typeId)) {
                views.push_back(view);
            }
        }
    }

    return views;
}

/// send messages to the active view
bool Document::sendMsgToViews(const char* pMsg)
{
    for (auto* v : d->baseViews) {
        if (v->onMsg(pMsg)) {
            return true;
        }
    }

    for (auto* v : d->passiveViews) {
        if (v->onMsg(pMsg)) {
            return true;
        }
    }

    return false;
}

bool Document::sendMsgToFirstView(const Base::Type& typeId, const char* pMsg)
{
    // first try the active view
    Gui::MDIView* view = getActiveView();
    if (view && view->isDerivedFrom(typeId)) {
        if (view->onMsg(pMsg)) {
            return true;
        }
    }

    // now try the other views
    std::list<Gui::MDIView*> views = getMDIViewsOfType(typeId);
    for (const auto& it : views) {
        if ((it != view) && it->onMsg(pMsg)) {
            return true;
        }
    }

    return false;
}

/// Getter for the active view
MDIView* Document::getActiveView() const
{
    // A Gui::Document can exist without a MainWindow in headless embedding and
    // during early/late application lifetime.  Prefer the window's active view
    // when one exists, but keep the document-local fallback authoritative.
    auto* mainWindow = getMainWindow();
    MDIView* active = mainWindow ? mainWindow->activeWindow() : nullptr;

    // get all MDI views of the document
    std::list<MDIView*> mdis = getMDIViews();

    // check whether the active view is part of this document
    bool ok = false;
    for (const auto& mdi : mdis) {
        if (mdi == active && !mdi->isDeleting()) {
            ok = true;
            break;
        }
    }

    if (ok) {
        return active;
    }

    // the active view is not part of this document, just use the last view
    for (auto rit = mdis.rbegin(); rit != mdis.rend(); ++rit) {
        if ((*rit)->isDeleting()) {
            continue;
        }
        if (auto* view3d = dynamic_cast<View3DInventor*>(*rit); view3d && !view3d->getViewer()) {
            continue;
        }
        // Some view is removed from window list for some reason, e.g. TechDraw
        // hidden page has view but not in the list. By right, the view will
        // self delete, but not the case for TechDraw, especially during
        // document restore.
        if (!mainWindow || mainWindow->windows().contains(*rit)
            || (*rit)->isDerivedFrom<View3DInventor>()) {
            return *rit;
        }
    }
    return nullptr;
}

MDIView* Document::setActiveView(const ViewProviderDocumentObject* vp, Base::Type typeId)
{
    MDIView* view = nullptr;
    if (!vp) {
        view = getActiveView();
    }
    else {
        view = vp->getMDIView();
        if (!view) {
            auto obj = vp->getObject();
            if (!obj) {
                view = getActiveView();
            }
            else {
                auto linked = obj->getLinkedObject(true);
                if (linked != obj) {
                    auto vpLinked = freecad_cast<ViewProviderDocumentObject*>(
                        Application::Instance->getViewProvider(linked)
                    );
                    if (vpLinked) {
                        view = vpLinked->getMDIView();
                    }
                }

                if (!view && typeId.isBad()) {
                    MDIView* active = getActiveView();
                    if (active && active->containsViewProvider(vp)) {
                        view = active;
                    }
                    else {
                        typeId = View3DInventor::getClassTypeId();
                    }
                }
            }
        }
    }

    if (!view || (!typeId.isBad() && !view->isDerivedFrom(typeId))) {
        view = nullptr;
        for (auto* v : d->baseViews) {
            if (v->isDerivedFrom<MDIView>() && (typeId.isBad() || v->isDerivedFrom(typeId))) {
                view = static_cast<MDIView*>(v);
                break;
            }
        }
    }

    if (!view && !typeId.isBad()) {
        view = createView(typeId);
    }

    if (view) {
        getMainWindow()->setActiveWindow(view);
    }

    return view;
}

/**
 * @brief Document::setActiveWindow
 * If this document is active and the view is part of it then it will be
 * activated. If the document is not active or if the view is already active
 * nothing is done.
 * @param view
 */
void Document::setActiveWindow(Gui::MDIView* view)
{
    // get the main window's active view
    MDIView* active = getMainWindow()->activeWindow();

    // view is already active
    if (active == view) {
        return;
    }

    // get all MDI views of the document
    std::list<MDIView*> mdis = getMDIViews();

    // this document is not active
    if (std::ranges::find(mdis, active) == mdis.end()) {
        return;
    }

    // the view is not part of the document
    if (std::ranges::find(mdis, view) == mdis.end()) {
        return;
    }

    getMainWindow()->setActiveWindow(view);
}

Gui::MDIView* Document::getViewOfNode(SoNode* node) const
{
    std::list<MDIView*> mdis = getMDIViewsOfType(View3DInventor::getClassTypeId());
    for (const auto& mdi : mdis) {
        auto view = static_cast<View3DInventor*>(mdi);
        if (view->getViewer()->searchNode(node)) {
            return mdi;
        }
    }

    return nullptr;
}

Gui::MDIView* Document::getViewOfViewProvider(const Gui::ViewProvider* vp) const
{
    return getViewOfNode(vp->getRoot());
}

Gui::MDIView* Document::getEditingViewOfViewProvider(Gui::ViewProvider* vp) const
{
    std::list<MDIView*> mdis = getMDIViewsOfType(View3DInventor::getClassTypeId());
    for (const auto& mdi : mdis) {
        auto view = static_cast<View3DInventor*>(mdi);
        View3DInventorViewer* viewer = view->getViewer();
        // there is only one 3d view which is in edit mode
        if (viewer->hasViewProvider(vp) && viewer->isEditingViewProvider()) {
            return mdi;
        }
    }

    return nullptr;
}

//--------------------------------------------------------------------------
// UNDO REDO transaction handling
//--------------------------------------------------------------------------
/** Open a new Undo transaction on the active document
 *  This method opens a new UNDO transaction on the active document. This transaction
 *  will later appear in the UNDO/REDO dialog with the name of the command. If the user
 *  recall the transaction everything changed on the document between OpenCommand() and
 *  CommitCommand will be undone (or redone). You can use an alternative name for the
 *  operation default is the command name.
 *  @see CommitCommand(),AbortCommand()
 */
int Document::openCommand(const char* sName)
{
    // M1: replay must not throw through Qt slots. The App check stays fail-loud
    // for every other caller; only the GUI transaction boundary absorbs replay.
    if (getDocument()->collaborationNotificationsReplaying()) {
        FC_WARN("Ignoring openCommand while collaboration notifications replay");
        return 0;
    }
    return getDocument()->openTransaction(App::TransactionName {.name = sName, .temporary = false});
}

void Document::commitCommand()
{
    if (getDocument()->collaborationNotificationsReplaying()) {
        FC_WARN("Ignoring commitCommand while collaboration notifications replay");
        return;
    }
    getDocument()->commitTransaction();
}

void Document::abortCommand()
{
    if (getDocument()->collaborationNotificationsReplaying()) {
        FC_WARN("Ignoring abortCommand while collaboration notifications replay");
        return;
    }
    getDocument()->abortTransaction();
}

bool Document::hasPendingCommand() const
{
    return getDocument()->hasPendingTransaction();
}

/// Get a string vector with the 'Undo' actions
std::vector<std::string> Document::getUndoVector() const
{
    return getDocument()->getAvailableUndoNames();
}

/// Get a string vector with the 'Redo' actions
std::vector<std::string> Document::getRedoVector() const
{
    return getDocument()->getAvailableRedoNames();
}

bool Document::checkTransactionID(bool undo, int iSteps)
{
    d->groupedUndoRedo = true;
    if (!iSteps) {
        return false;
    }

    std::vector<int> ids;
    for (int i = 0; i < iSteps; i++) {
        int id = getDocument()->getTransactionID(undo, i);
        if (!id) {
            break;
        }
        ids.push_back(id);
    }
    std::set<App::Document*> prompts;
    std::map<App::Document*, int> dmap;
    for (auto doc : App::GetApplication().getDocuments()) {
        if (doc == getDocument()) {
            continue;
        }
        for (auto id : ids) {
            int steps = undo ? doc->getAvailableUndos(id) : doc->getAvailableRedos(id);
            if (!steps) {
                continue;
            }
            int& currentSteps = dmap[doc];
            if (currentSteps + 1 != steps) {
                prompts.insert(doc);
            }
            if (currentSteps < steps) {
                currentSteps = steps;
            }
        }
    }
    if (!prompts.empty()) {
        std::ostringstream str;
        int i = 0;
        for (auto doc : prompts) {
            if (i++ == 5) {
                str << "...\n";
                break;
            }
            str << "    " << doc->getName() << "\n";
        }
        int ret = QMessageBox::warning(
            getMainWindow(),
            undo ? QObject::tr("Undo") : QObject::tr("Redo"),
            QStringLiteral("%1,\n%2%3")
                .arg(
                    QObject::tr(
                        "There are grouped transactions in the following documents with "
                        "other preceding transactions"
                    ),
                    QString::fromStdString(str.str()),
                    QObject::tr(
                        "Choose 'Yes' to roll back all preceding transactions.\n"
                        "Choose 'No' to roll back in the active document only.\n"
                        "Choose 'Abort' to abort"
                    )
                ),
            QMessageBox::Yes | QMessageBox::No | QMessageBox::Abort,
            QMessageBox::Yes
        );
        if (ret == QMessageBox::Abort) {
            return false;
        }
        if (ret == QMessageBox::No) {
            d->groupedUndoRedo = false;
            return true;
        }
        // The lane admits and replays all participants as one group.
    }
    return true;
}

bool Document::isPerformingTransaction() const
{
    return d->_isTransacting;
}

/// Will UNDO one or more steps
void Document::undo(int iSteps)
{
    if (!checkTransactionID(true, iSteps)) {
        return;
    }

    // Mark before trySubmit so AutoSaver / observers see the in-flight
    // transaction even if the lane completes the undo before we return.
    d->_isTransacting = true;
    const auto outcome = submitDocumentKindCommand(
        *getDocument(),
        App::DocumentCommandKind::Undo,
        iSteps, d->groupedUndoRedo);
    if (!outcome.accepted()) {
        d->_isTransacting = false;
        reportDocumentCommandSubmitBlocked(*getDocument(), outcome);
        return;
    }

    if (!d->undoRedoCompletionAnchor) {
        d->undoRedoCompletionAnchor = std::make_shared<UndoRedoCompletionAnchor>();
    }
    d->undoRedoCompletionAnchor->active.store(true, std::memory_order_release);
    d->undoRedoCompletionAnchor->inFlightCommandId.store(
        outcome.commandId,
        std::memory_order_release);
    scheduleUndoRedoCommandCompletion(
        getDocument()->getName(),
        getDocument()->executionHandle().identity(),
        outcome.commandId,
        App::DocumentCommandKind::Undo,
        d->undoRedoCompletionAnchor);
}

/// Will REDO one or more steps
void Document::redo(int iSteps)
{
    if (!checkTransactionID(false, iSteps)) {
        return;
    }

    d->_isTransacting = true;
    const auto outcome = submitDocumentKindCommand(
        *getDocument(),
        App::DocumentCommandKind::Redo,
        iSteps, d->groupedUndoRedo);
    if (!outcome.accepted()) {
        d->_isTransacting = false;
        reportDocumentCommandSubmitBlocked(*getDocument(), outcome);
        return;
    }

    if (!d->undoRedoCompletionAnchor) {
        d->undoRedoCompletionAnchor = std::make_shared<UndoRedoCompletionAnchor>();
    }
    d->undoRedoCompletionAnchor->active.store(true, std::memory_order_release);
    d->undoRedoCompletionAnchor->inFlightCommandId.store(
        outcome.commandId,
        std::memory_order_release);
    scheduleUndoRedoCommandCompletion(
        getDocument()->getName(),
        getDocument()->executionHandle().identity(),
        outcome.commandId,
        App::DocumentCommandKind::Redo,
        d->undoRedoCompletionAnchor);
}

void Document::finishExecutionLaneSave(const App::DocumentCommandState state)
{
    if (state != App::DocumentCommandState::Completed || !d->_pcDocument) {
        return;
    }
    slotFileChangeStateChanged(*d->_pcDocument);
    const char* savedPath = d->_pcDocument->FileName.getValue();
    if (savedPath && savedPath[0] != '\0') {
        if (auto* window = getMainWindow()) {
            window->appendRecentFile(QString::fromUtf8(savedPath));
        }
    }
}

void Document::finishExecutionLaneUndoRedo(const App::DocumentCommandKind kind,
                                             const App::DocumentCommandState state,
                                             const App::DocumentCommandId commandId)
{
    if (!d->undoRedoCompletionAnchor
        || d->undoRedoCompletionAnchor->inFlightCommandId.load(std::memory_order_acquire)
            != commandId) {
        return;
    }
    d->undoRedoCompletionAnchor->inFlightCommandId.store(0, std::memory_order_release);
    d->_isTransacting = false;
    if (state != App::DocumentCommandState::Completed) {
        return;
    }
    // App undo/redo already emitted becameStable while Gui::_isTransacting was
    // still true, so AutoSaver deferred. Re-emit now that the Gui transaction
    // flag is clear so deferred recovery can proceed.
    if (d->_pcDocument) {
        d->_pcDocument->emitCollaborationBecameStable();
    }
    if (kind == App::DocumentCommandKind::Undo) {
        App::GetApplication().signalUndo();
    }
    else if (kind == App::DocumentCommandKind::Redo) {
        App::GetApplication().signalRedo();
        onExecutionLaneRedoCompleted();
    }
}

void Document::onExecutionLaneRedoCompleted()
{
    for (auto it : d->_redoViewProviders) {
        handleChildren3D(it);
    }
    d->_redoViewProviders.clear();
}

void Document::setPendingLaneCloseAfterSave(const PendingLaneCloseKind kind) noexcept
{
    d->_pendingLaneClose = kind;
}

void Document::cancelPendingLaneClose(const PendingLaneCloseKind kind) noexcept
{
    if (d->_pendingLaneClose == kind) {
        d->_pendingLaneClose = PendingLaneCloseKind::None;
    }
}

bool Document::isPendingLaneClose() const noexcept
{
    return d->_pendingLaneClose != PendingLaneCloseKind::None;
}

Document::PendingLaneCloseKind Document::consumePendingLaneClose() noexcept
{
    const auto kind = d->_pendingLaneClose;
    d->_pendingLaneClose = PendingLaneCloseKind::None;
    return kind;
}

void Document::suppressNextSavePrompt() noexcept
{
    d->_suppressSavePrompt = true;
}

void Document::markSkipSaveOnClose() noexcept
{
    d->_skipSaveOnClose = true;
}

bool Document::skipsSaveOnClose() const noexcept
{
    return d->_skipSaveOnClose;
}

bool Document::consumeSkipSaveOnClose() noexcept
{
    const bool skip = d->_skipSaveOnClose;
    d->_skipSaveOnClose = false;
    return skip;
}

void Document::reissueDocumentClose()
{
    d->_suppressSavePrompt = true;
    if (!d->_pcDocument) {
        return;
    }
    const auto views = getMDIViews();
    if (views.empty()) {
        Command::doCommand(
            Command::Doc,
            "App.getDocument(\"%s\").closeAsync()",
            d->_pcDocument->getName());
        return;
    }
    QList<QPointer<QMdiSubWindow>> subWindows;
    QList<QPointer<MDIView>> looseViews;
    for (auto* view : views) {
        if (auto* sub = qobject_cast<QMdiSubWindow*>(view->parentWidget())) {
            subWindows.append(sub);
        }
        else {
            looseViews.append(view);
        }
    }
    for (const auto& sub : subWindows) {
        if (sub) {
            sub->close();
        }
    }
    for (const auto& view : looseViews) {
        if (view) {
            view->close();
        }
    }
}

PyObject* Document::getPyObject()
{
    _pcDocPy->IncRef();
    return _pcDocPy;
}

void Document::handleChildren3D(ViewProvider* viewProvider, bool deleting)
{
    // check for children
    if (viewProvider && viewProvider->getChildRoot()) {
        std::vector<App::DocumentObject*> children = viewProvider->claimChildren3D();
        SoGroup* childGroup = viewProvider->getChildRoot();
        SoGroup* frontGroup = viewProvider->getFrontRoot();
        SoGroup* backGroup = viewProvider->getFrontRoot();

        // size not the same -> build up the list new
        if (deleting || childGroup->getNumChildren() != static_cast<int>(children.size())) {

            std::set<ViewProviderDocumentObject*> oldChildren;
            for (int i = 0, count = childGroup->getNumChildren(); i < count; ++i) {
                auto it = d->_CoinMap.find(static_cast<SoSeparator*>(childGroup->getChild(i)));
                if (it == d->_CoinMap.end()) {
                    continue;
                }
                oldChildren.insert(it->second);
            }

            Gui::coinRemoveAllChildren(childGroup);
            Gui::coinRemoveAllChildren(frontGroup);
            Gui::coinRemoveAllChildren(backGroup);

            if (!deleting) {
                for (const auto& it : children) {
                    if (auto ChildViewProvider
                        = dynamic_cast<ViewProviderDocumentObject*>(getViewProvider(it))) {
                        auto itOld = oldChildren.find(ChildViewProvider);
                        if (itOld != oldChildren.end()) {
                            oldChildren.erase(itOld);
                        }

                        if (SoSeparator* childRootNode = ChildViewProvider->getRoot()) {
                            if (childRootNode == childGroup) {
                                Base::Console().warning(
                                    "Document::handleChildren3D: Do not add "
                                    "group of '{}' to itself\n",
                                    it->getNameInDocument()
                                );
                            }
                            else if (childGroup) {
                                childGroup->addChild(childRootNode);
                            }
                        }

                        if (SoSeparator* childFrontNode = ChildViewProvider->getFrontRoot()) {
                            if (childFrontNode == frontGroup) {
                                Base::Console().warning(
                                    "Document::handleChildren3D: Do not add "
                                    "foreground group of '{}' to itself\n",
                                    it->getNameInDocument()
                                );
                            }
                            else if (frontGroup) {
                                frontGroup->addChild(childFrontNode);
                            }
                        }

                        if (SoSeparator* childBackNode = ChildViewProvider->getBackRoot()) {
                            if (childBackNode == backGroup) {
                                Base::Console().warning(
                                    "Document::handleChildren3D: Do not add "
                                    "background group of '{}' to itself\n",
                                    it->getNameInDocument()
                                );
                            }
                            else if (backGroup) {
                                backGroup->addChild(childBackNode);
                            }
                        }

                        // cycling to all views of the document to remove the viewprovider from the
                        // viewer itself
                        for (Gui::BaseView* vIt : d->baseViews) {
                            auto activeView = dynamic_cast<View3DInventor*>(vIt);
                            if (activeView
                                && activeView->getViewer()->hasViewProvider(ChildViewProvider)) {
                                // @Note hasViewProvider()
                                // remove the viewprovider serves the purpose of detaching the
                                // inventor nodes from the top level root in the viewer. However, if
                                // some of the children were grouped beneath the object earlier they
                                // are not anymore part of the toplevel inventor node. we need to
                                // check for that.
                                activeView->getViewer()->removeViewProvider(ChildViewProvider);
                            }
                        }
                    }
                }
            }

            // add the remaining old children back to toplevel invertor node
            for (auto vpd : oldChildren) {
                auto obj = vpd->getObject();
                if (!obj || !obj->isAttachedToDocument()) {
                    continue;
                }

                for (BaseView* view : d->baseViews) {
                    auto activeView = dynamic_cast<View3DInventor*>(view);
                    if (activeView && !activeView->getViewer()->hasViewProvider(vpd)) {
                        activeView->getViewer()->addViewProvider(vpd);
                    }
                }
            }
        }
    }
}

void Document::toggleInSceneGraph(ViewProvider* vp)
{
    // FIXME: What's the point of having this function?
    //
    for (auto view : d->baseViews) {
        auto activeView = dynamic_cast<View3DInventor*>(view);
        if (!activeView) {
            continue;
        }

        auto root = vp->getRoot();
        if (!root) {
            continue;
        }

        auto scenegraph = dynamic_cast<SoGroup*>(activeView->getViewer()->getSceneGraph());
        if (!scenegraph) {
            continue;
        }

        // If it cannot be added then only check the top-level nodes
        if (!vp->canAddToSceneGraph()) {
            int idx = scenegraph->findChild(root);
            if (idx >= 0) {
                scenegraph->removeChild(idx);
            }
        }
        else {
            // Do a deep search of the scene because the root node
            // isn't necessarily a top-level node when claimed by
            // another view provider.
            // This is to avoid to add a node twice to the scene.
            SoSearchAction sa;
            sa.setNode(root);
            sa.setSearchingAll(false);
            sa.apply(scenegraph);

            SoPath* path = sa.getPath();
            if (!path) {
                scenegraph->addChild(root);
            }
        }
    }
}

void Document::slotChangePropertyEditor(const App::Document& doc, const App::Property& Prop)
{
    if (getDocument() == &doc) {
        FC_LOG(Prop.getFullName() << " editor changed");
        if (auto* mainWindow = getMainWindow()) {
            mainWindow->setUserSchema(doc.UnitSystem.getValue());
        }
    }
}

std::vector<App::DocumentObject*> Document::getTreeRootObjects() const
{
    std::vector<App::DocumentObject*> docObjects = d->_pcDocument->getObjects();
    std::unordered_map<App::DocumentObject*, bool> rootMap;
    for (auto it : docObjects) {
        rootMap[it] = true;
    }

    for (auto obj : docObjects) {
        ViewProvider* vp = Application::Instance->getViewProvider(obj);
        if (!vp) {
            continue;
        }

        std::vector<App::DocumentObject*> children = vp->claimChildren();
        for (auto child : children) {
            rootMap[child] = false;
        }
    }

    std::vector<App::DocumentObject*> rootObjs;
    for (const auto& it : rootMap) {
        if (it.second) {
            rootObjs.push_back(it.first);
        }
    }
    return rootObjs;
}

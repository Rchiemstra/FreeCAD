// SPDX-License-Identifier: LGPL-2.1-or-later

#include <gtest/gtest.h>

#include <string>

#include <QApplication>
#include <QCoreApplication>
#include <QEvent>

#include <Inventor/SbRotation.h>
#include <Inventor/SbVec3f.h>
#include <Inventor/SbViewportRegion.h>
#include <Inventor/SoRenderManager.h>
#include <Inventor/actions/SoHandleEventAction.h>
#include <Inventor/actions/SoSearchAction.h>
#include <Inventor/events/SoLocation2Event.h>
#include <Inventor/events/SoMouseButtonEvent.h>
#include <Inventor/nodes/SoGroup.h>
#include <Inventor/nodes/SoOrthographicCamera.h>
#include <Inventor/nodes/SoSeparator.h>

#include <CXX/Objects.hxx>

#include <App/Application.h>
#include <App/Datums.h>
#include <App/Document.h>
#include <App/Origin.h>
#include <App/Part.h>
#include <Base/Interpreter.h>
#include <Base/Placement.h>
#include <Base/Vector3D.h>
#include <Gui/Application.h>
#include <Gui/Document.h>
#include <Gui/MainWindow.h>
#include <Gui/Selection/Selection.h>
#include <Gui/Selection/SoFCSelectionAction.h>
#include <Gui/Selection/SoFCUnifiedSelection.h>
#include <Gui/View3DInventor.h>
#include <Gui/View3DInventorViewer.h>
#include <Gui/ViewProviderGeometryObject.h>
#include <Gui/ViewProviderPart.h>
#include <Gui/ViewProviderPlane.h>

#include <src/App/InitApplication.h>

namespace
{

class RejectAllGate: public Gui::SelectionGate
{
public:
    bool allow(App::Document*, App::DocumentObject*, const char*) override
    {
        notAllowedReason = "rejected by test gate";
        return false;
    }
};

class SelectionNestedSelectableTest: public ::testing::Test
{
protected:
    static void SetUpTestSuite()
    {
        if (qgetenv("QT_QPA_PLATFORM").isEmpty()) {
            qputenv("QT_QPA_PLATFORM", "offscreen");
        }
        if (!QApplication::instance()) {
            static int argc = 1;
            static char name[] = "SelectionNestedSelectableTest";
            static char* argv[] = {name, nullptr};
            new QApplication(argc, argv);
        }
        tests::initApplication();
        if (!Gui::Application::Instance) {
            Gui::Application::initApplication();
            Gui::Application::initOpenInventor();
            new Gui::Application(true);
        }
        if (!Gui::MainWindow::getInstance()) {
            new Gui::MainWindow();
        }
    }

    void SetUp() override
    {
        Gui::Selection().rmvSelectionGate();
        Gui::Selection().enablePickedList(false);
        Gui::Selection().rmvPreselect();
        Gui::Selection().clearSelection();

        App::DocumentInitFlags flags;
        flags.createView = false;
        docName = App::GetApplication().getUniqueDocumentName("nested_selectable_test");
        document = App::GetApplication().newDocument(docName.c_str(), "testUser", flags);
        ASSERT_NE(document, nullptr);

        guiDocument = Gui::Application::Instance->getDocument(document);
        ASSERT_NE(guiDocument, nullptr);

        view = dynamic_cast<Gui::View3DInventor*>(
            guiDocument->createView(Gui::View3DInventor::getClassTypeId())
        );
        ASSERT_NE(view, nullptr);
        viewer = view->getViewer();
        ASSERT_NE(viewer, nullptr);

        Gui::getMainWindow()->setActiveWindow(view);
        QApplication::processEvents();

        outerPart = static_cast<App::Part*>(document->addObject("App::Part", "OuterAssembly"));
        ASSERT_NE(outerPart, nullptr);
        hidePartOrigin(outerPart);

        unselectableChild = addPlane("UnselectableChild", Base::Vector3d(-100.0, 0.0, 0.0));
        outerPart->addObject(unselectableChild);

        selectableSibling = addPlane("SelectableSibling", Base::Vector3d(100.0, 0.0, 0.0));
        outerPart->addObject(selectableSibling);

        unselectableBehindSibling
            = addPlane("UnselectableBehindSibling", Base::Vector3d(100.0, 0.0, -5.0));
        outerPart->addObject(unselectableBehindSibling);

        innerPart = static_cast<App::Part*>(document->addObject("App::Part", "InnerSubAssembly"));
        ASSERT_NE(innerPart, nullptr);
        innerPart->Placement.setValue(
            Base::Placement(Base::Vector3d(0.0, 100.0, 0.0), Base::Rotation())
        );
        hidePartOrigin(innerPart);
        outerPart->addObject(innerPart);

        leafUnderUnselectableContainer
            = addPlane("LeafUnderUnselectable", Base::Vector3d(0.0, 0.0, 0.0));
        innerPart->addObject(leafUnderUnselectableContainer);

        topUnselectable = addPlane("TopUnselectable", Base::Vector3d(0.0, -100.0, 0.0));
        topSelectable = addPlane("TopSelectable", Base::Vector3d(-100.0, -100.0, 0.0));

        document->recompute();
        QApplication::processEvents();

        setSelectable(outerPart, true);
        setSelectable(unselectableChild, false);
        setSelectable(selectableSibling, true);
        setSelectable(unselectableBehindSibling, false);
        setSelectable(innerPart, false);
        setSelectable(leafUnderUnselectableContainer, true);
        setSelectable(topUnselectable, false);
        setSelectable(topSelectable, true);

        configureOrthographicCamera();
        QApplication::processEvents();
    }

    void TearDown() override
    {
        Gui::Selection().rmvSelectionGate();
        Gui::Selection().enablePickedList(false);
        Gui::Selection().rmvPreselect();
        Gui::Selection().clearSelection();
        if (App::GetApplication().getDocument(docName.c_str())) {
            EXPECT_TRUE(App::GetApplication().closeDocument(docName.c_str()));
        }
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        QApplication::processEvents();
    }

    App::Plane* addPlane(const char* name, const Base::Vector3d& pos)
    {
        auto* plane = static_cast<App::Plane*>(document->addObject("App::Plane", name));
        if (plane) {
            plane->Placement.setValue(Base::Placement(pos, Base::Rotation()));
        }
        return plane;
    }

    void hidePartOrigin(App::Part* part)
    {
        if (auto* origin = part->Origin.getValue()) {
            if (auto* vp = guiDocument->getViewProvider(origin)) {
                vp->hide();
            }
        }
    }

    void setSelectable(App::DocumentObject* obj, bool selectable)
    {
        auto* vp = dynamic_cast<Gui::ViewProviderGeometryObject*>(guiDocument->getViewProvider(obj));
        ASSERT_NE(vp, nullptr);
        vp->Selectable.setValue(selectable);
        ASSERT_EQ(vp->isSelectable(), selectable);
    }

    void configureOrthographicCamera()
    {
        viewer->setCameraType(SoOrthographicCamera::getClassTypeId());
        auto* camera = viewer->getCamera();
        ASSERT_NE(camera, nullptr);
        camera->position = SbVec3f(0.0F, 0.0F, 500.0F);
        camera->orientation = SbRotation::identity();
        camera->nearDistance = 1.0F;
        camera->farDistance = 1000.0F;
        camera->focalDistance = 500.0F;
        static_cast<SoOrthographicCamera*>(camera)->height = 400.0F;
        viewer->getSoRenderManager()->setViewportRegion(SbViewportRegion(400, 400));
        viewer->setPickRadius(5.0F);
    }

    SbVec2s project(const SbVec3f& worldPos) const
    {
        return viewer->getPointOnViewport(worldPos);
    }

    void sendMouseMove(const SbVec3f& worldPos)
    {
        SoHandleEventAction action(viewer->getSoRenderManager()->getViewportRegion());
        action.setPickRadius(viewer->getPickRadius());
        SoLocation2Event event;
        event.setPosition(project(worldPos));
        action.setEvent(&event);
        action.apply(viewer->getSoRenderManager()->getSceneGraph());
    }

    void sendMouseClick(const SbVec3f& worldPos)
    {
        SoHandleEventAction action(viewer->getSoRenderManager()->getViewportRegion());
        action.setPickRadius(viewer->getPickRadius());
        SoMouseButtonEvent event;
        event.setButton(SoMouseButtonEvent::BUTTON1);
        event.setState(SoButtonEvent::UP);
        event.setPosition(project(worldPos));
        action.setEvent(&event);
        action.apply(viewer->getSoRenderManager()->getSceneGraph());
    }

    int groupOnTopPreSelCount() const
    {
        SoSearchAction search;
        search.setName(SbName("GroupOnTopPreSel"));
        search.setInterest(SoSearchAction::FIRST);
        search.apply(viewer->getSoRenderManager()->getSceneGraph());
        SoPath* path = search.getPath();
        if (!path) {
            return -1;
        }
        auto* group = dynamic_cast<SoGroup*>(path->getTail());
        return group ? group->getNumChildren() : -1;
    }

    std::string docName;
    App::Document* document {nullptr};
    Gui::Document* guiDocument {nullptr};
    Gui::View3DInventor* view {nullptr};
    Gui::View3DInventorViewer* viewer {nullptr};
    App::Part* outerPart {nullptr};
    App::Plane* unselectableChild {nullptr};
    App::Plane* selectableSibling {nullptr};
    App::Plane* unselectableBehindSibling {nullptr};
    App::Part* innerPart {nullptr};
    App::Plane* leafUnderUnselectableContainer {nullptr};
    App::Plane* topUnselectable {nullptr};
    App::Plane* topSelectable {nullptr};
};

}  // namespace

TEST_F(SelectionNestedSelectableTest, MouseMotionIgnoresUnselectableNestedChildAndPreselectsSibling)
{
    const SbVec3f unselectablePos(-100.0F, 0.0F, 0.0F);
    const SbVec3f siblingPos(100.0F, 0.0F, 0.0F);
    const SbVec3f nestedContainerPos(0.0F, 100.0F, 0.0F);

    sendMouseMove(unselectablePos);
    EXPECT_FALSE(Gui::Selection().hasPreselection());
    EXPECT_FALSE(Gui::SoFCUnifiedSelection::hasHighlight());

    sendMouseMove(siblingPos);
    ASSERT_TRUE(Gui::Selection().hasPreselection());
    EXPECT_TRUE(Gui::SoFCUnifiedSelection::hasHighlight());
    const auto& presel = Gui::Selection().getPreselection();
    EXPECT_STREQ(presel.pObjectName, "OuterAssembly");
    EXPECT_EQ(std::string(presel.pSubName).rfind("SelectableSibling.", 0), 0U);

    // Moving from a selectable sibling onto an unselectable child must clear preselection.
    sendMouseMove(unselectablePos);
    EXPECT_FALSE(Gui::Selection().hasPreselection());
    EXPECT_FALSE(Gui::SoFCUnifiedSelection::hasHighlight());

    // A selectable leaf inside an unselectable nested container must also be ignored.
    sendMouseMove(nestedContainerPos);
    EXPECT_FALSE(Gui::Selection().hasPreselection());
    EXPECT_FALSE(Gui::SoFCUnifiedSelection::hasHighlight());

    // Top-level unselectable objects remain unpreselectable too.
    sendMouseMove(SbVec3f(0.0F, -100.0F, 0.0F));
    EXPECT_FALSE(Gui::Selection().hasPreselection());
    EXPECT_FALSE(Gui::SoFCUnifiedSelection::hasHighlight());

    // Existing selection-gate handling for selectable siblings must remain intact.
    Gui::Selection().addSelectionGate(new RejectAllGate(), Gui::ResolveMode::NoResolve);
    sendMouseMove(siblingPos);
    EXPECT_FALSE(Gui::Selection().hasPreselection());
    Gui::Selection().rmvSelectionGate();

    sendMouseMove(siblingPos);
    EXPECT_TRUE(Gui::Selection().hasPreselection());
}

TEST_F(SelectionNestedSelectableTest, MouseClickIgnoresUnselectableNestedChildSingleAndMultiPick)
{
    const SbVec3f unselectablePos(-100.0F, 0.0F, 0.0F);
    const SbVec3f siblingPos(100.0F, 0.0F, 0.0F);
    const SbVec3f nestedContainerPos(0.0F, 100.0F, 0.0F);

    // Single-pick click path.
    Gui::Selection().enablePickedList(false);
    sendMouseClick(unselectablePos);
    EXPECT_TRUE(Gui::Selection().getSelection(docName.c_str(), Gui::ResolveMode::NoResolve).empty());

    sendMouseClick(nestedContainerPos);
    EXPECT_TRUE(Gui::Selection().getSelection(docName.c_str(), Gui::ResolveMode::NoResolve).empty());

    // Clicking the selectable sibling (which has an unselectable plane behind it) selects only the sibling.
    sendMouseClick(siblingPos);
    auto sel = Gui::Selection().getSelection(docName.c_str(), Gui::ResolveMode::NoResolve);
    ASSERT_EQ(sel.size(), 1U);
    EXPECT_STREQ(sel.front().FeatName, "OuterAssembly");
    EXPECT_EQ(std::string(sel.front().SubName).rfind("SelectableSibling.", 0), 0U);

    // Multi-pick (picked-list) click path.
    Gui::Selection().clearSelection();
    Gui::Selection().enablePickedList(true);
    sendMouseClick(unselectablePos);
    EXPECT_TRUE(Gui::Selection().getSelection(docName.c_str(), Gui::ResolveMode::NoResolve).empty());
    EXPECT_TRUE(Gui::Selection().getPickedList(docName.c_str()).empty());

    sendMouseClick(siblingPos);
    sel = Gui::Selection().getSelection(docName.c_str(), Gui::ResolveMode::NoResolve);
    ASSERT_EQ(sel.size(), 1U);
    EXPECT_STREQ(sel.front().FeatName, "OuterAssembly");
    EXPECT_EQ(std::string(sel.front().SubName).rfind("SelectableSibling.", 0), 0U);
}

TEST_F(SelectionNestedSelectableTest, PreselectionActionsSkipUnselectableNestedProviders)
{
    // 1. SoFCPreselectionAction (SetPreselect): selectable sibling highlights cleanly.
    viewer->onSelectionChanged(Gui::SelectionChanges(
        Gui::SelectionChanges::SetPreselect,
        docName,
        "OuterAssembly",
        "SelectableSibling."
    ));
    EXPECT_TRUE(Gui::SoFCUnifiedSelection::hasHighlight());

    // Unselectable nested child must clear prior highlight and skip highlighting.
    viewer->onSelectionChanged(Gui::SelectionChanges(
        Gui::SelectionChanges::SetPreselect,
        docName,
        "OuterAssembly",
        "UnselectableChild."
    ));
    EXPECT_FALSE(Gui::SoFCUnifiedSelection::hasHighlight());

    // Selectable leaf inside unselectable intermediate container must also skip highlighting.
    viewer->onSelectionChanged(Gui::SelectionChanges(
        Gui::SelectionChanges::SetPreselect,
        docName,
        "OuterAssembly",
        "InnerSubAssembly.LeafUnderUnselectable."
    ));
    EXPECT_FALSE(Gui::SoFCUnifiedSelection::hasHighlight());

    // Top-level selectable object with empty subname still highlights normally.
    viewer->onSelectionChanged(Gui::SelectionChanges(
        Gui::SelectionChanges::SetPreselect,
        docName,
        "TopSelectable",
        ""
    ));
    EXPECT_TRUE(Gui::SoFCUnifiedSelection::hasHighlight());

    // Top-level unselectable object must not fall back to highlighting its root.
    viewer->onSelectionChanged(Gui::SelectionChanges(
        Gui::SelectionChanges::SetPreselect,
        docName,
        "TopUnselectable",
        ""
    ));
    EXPECT_FALSE(Gui::SoFCUnifiedSelection::hasHighlight());

    // 2. SoFCSelectionAction (SetPreselectSignal): selectable sibling highlights and preselects.
    viewer->onSelectionChanged(Gui::SelectionChanges(
        Gui::SelectionChanges::SetPreselectSignal,
        docName,
        "OuterAssembly",
        "SelectableSibling."
    ));
    EXPECT_TRUE(Gui::SoFCUnifiedSelection::hasHighlight());
    EXPECT_TRUE(Gui::Selection().hasPreselection());

    // Unselectable nested child via SetPreselectSignal must clear prior highlight/preselection.
    viewer->onSelectionChanged(Gui::SelectionChanges(
        Gui::SelectionChanges::SetPreselectSignal,
        docName,
        "OuterAssembly",
        "UnselectableChild."
    ));
    EXPECT_FALSE(Gui::SoFCUnifiedSelection::hasHighlight());
    EXPECT_FALSE(Gui::Selection().hasPreselection());

    // Selectable leaf under unselectable nested container via SetPreselectSignal must also skip.
    viewer->onSelectionChanged(Gui::SelectionChanges(
        Gui::SelectionChanges::SetPreselectSignal,
        docName,
        "OuterAssembly",
        "InnerSubAssembly.LeafUnderUnselectable."
    ));
    EXPECT_FALSE(Gui::SoFCUnifiedSelection::hasHighlight());
    EXPECT_FALSE(Gui::Selection().hasPreselection());

    // 3. SoFCSelectionAction (AddSelection) continues to respect hierarchy selectability.
    viewer->onSelectionChanged(Gui::SelectionChanges(
        Gui::SelectionChanges::AddSelection,
        docName,
        "OuterAssembly",
        "SelectableSibling."
    ));
    viewer->onSelectionChanged(Gui::SelectionChanges(
        Gui::SelectionChanges::AddSelection,
        docName,
        "OuterAssembly",
        "UnselectableChild."
    ));
}

TEST_F(SelectionNestedSelectableTest, PreselectionActionSkipsMissingViewProvider)
{
    viewer->onSelectionChanged(Gui::SelectionChanges(
        Gui::SelectionChanges::SetPreselect,
        docName,
        "OuterAssembly",
        "SelectableSibling."
    ));
    ASSERT_TRUE(Gui::SoFCUnifiedSelection::hasHighlight());

    viewer->onSelectionChanged(Gui::SelectionChanges(
        Gui::SelectionChanges::SetPreselect,
        docName,
        "NonExistentObject",
        ""
    ));
    EXPECT_FALSE(Gui::SoFCUnifiedSelection::hasHighlight());
}

TEST_F(SelectionNestedSelectableTest, CheckGroupOnTopSkipsChildUnderUnselectableIntermediateContainer)
{
    auto* leafVp = dynamic_cast<Gui::ViewProviderDocumentObject*>(
        guiDocument->getViewProvider(leafUnderUnselectableContainer)
    );
    auto* siblingVp = dynamic_cast<Gui::ViewProviderDocumentObject*>(
        guiDocument->getViewProvider(selectableSibling)
    );
    ASSERT_NE(leafVp, nullptr);
    ASSERT_NE(siblingVp, nullptr);
    leafVp->OnTopWhenSelected.setValue(1L);
    siblingVp->OnTopWhenSelected.setValue(1L);

    viewer->onSelectionChanged(Gui::SelectionChanges(
        Gui::SelectionChanges::SetPreselect,
        docName,
        "OuterAssembly",
        "InnerSubAssembly.LeafUnderUnselectable.",
        {},
        0.0F,
        0.0F,
        0.0F,
        Gui::SelectionChanges::MsgSource::TreeView
    ));
    EXPECT_EQ(groupOnTopPreSelCount(), 0);

    viewer->onSelectionChanged(Gui::SelectionChanges(
        Gui::SelectionChanges::SetPreselect,
        docName,
        "OuterAssembly",
        "SelectableSibling.",
        {},
        0.0F,
        0.0F,
        0.0F,
        Gui::SelectionChanges::MsgSource::TreeView
    ));
    EXPECT_GT(groupOnTopPreSelCount(), 0);
}

TEST_F(SelectionNestedSelectableTest, View3DObjectInfoQueriesIgnoreUnselectableNestedChild)
{
    // View3DInventor::getObjInfoRay
    Base::Vector3d dir(0.0, 0.0, -1.0);
    Base::Vector3d unselectableStart(-100.0, 0.0, 500.0);
    Base::Vector3d nestedContainerStart(0.0, 100.0, 500.0);
    Base::Vector3d siblingStart(100.0, 0.0, 500.0);

    auto rayUnselectable = view->getObjInfoRay(&unselectableStart, &dir);
    EXPECT_FALSE(rayUnselectable.isValid);

    auto rayNestedContainer = view->getObjInfoRay(&nestedContainerStart, &dir);
    EXPECT_FALSE(rayNestedContainer.isValid);

    auto raySibling = view->getObjInfoRay(&siblingStart, &dir);
    EXPECT_TRUE(raySibling.isValid);
    EXPECT_EQ(raySibling.object, "SelectableSibling");

    // View3DInventorPy::getObjectInfo and getObjectsInfo
    const SbVec2s unselectablePx = project(SbVec3f(-100.0F, 0.0F, 0.0F));
    const SbVec2s nestedContainerPx = project(SbVec3f(0.0F, 100.0F, 0.0F));
    const SbVec2s siblingPx = project(SbVec3f(100.0F, 0.0F, 0.0F));

    Base::PyGILStateLocker lock;
    Py::Object pyView(view->getPyObject(), true);

    auto callQuery = [&pyView](const char* method, const SbVec2s& px) {
        Py::Tuple pt(2);
        pt.setItem(0, Py::Long(px[0]));
        pt.setItem(1, Py::Long(px[1]));
        Py::Tuple args(1);
        args.setItem(0, pt);
        return pyView.callMemberFunction(method, args);
    };

    EXPECT_TRUE(callQuery("getObjectInfo", unselectablePx).isNone());
    EXPECT_TRUE(callQuery("getObjectInfo", nestedContainerPx).isNone());

    Py::Object siblingInfo = callQuery("getObjectInfo", siblingPx);
    ASSERT_TRUE(siblingInfo.isDict());
    EXPECT_EQ(std::string(Py::String(Py::Dict(siblingInfo)["Object"])), "SelectableSibling");

    Py::Object unselectableList = callQuery("getObjectsInfo", unselectablePx);
    ASSERT_TRUE(unselectableList.isList());
    EXPECT_EQ(Py::List(unselectableList).length(), 0U);

    Py::Object siblingList = callQuery("getObjectsInfo", siblingPx);
    ASSERT_TRUE(siblingList.isList());
    Py::List siblingEntries(siblingList);
    ASSERT_GT(siblingEntries.length(), 0U);
    for (Py::Sequence::size_type i = 0; i < siblingEntries.length(); ++i) {
        EXPECT_EQ(
            std::string(Py::String(Py::Dict(siblingEntries[i])["Object"])),
            "SelectableSibling"
        );
    }
}

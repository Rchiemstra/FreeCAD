// SPDX-License-Identifier: LGPL-2.1-or-later

#include <gtest/gtest.h>

#include "TestCoverage.h"

#include <cstdlib>
#include <chrono>
#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>
#include <thread>
#include <vector>
#include <QApplication>
#include <QEventLoop>
#include <QLabel>
#include <QPointer>
#include <QTimer>
#include <App/Document.h>
#include <App/DocumentExecutionLane.h>
#include <Base/Interpreter.h>
#include <Base/Tools.h>
#include <Gui/Application.h>
#include <Gui/Control.h>
#include <Gui/DockWindowManager.h>
#include <Gui/Document.h>
#include <Gui/MainWindow.h>
#include <Gui/TaskView/TaskView.h>
#include <Gui/TranslateManip.h>
#include <Gui/View3DInventor.h>
#include <Inventor/nodes/SoCoordinate3.h>
#include <Inventor/nodes/SoSeparator.h>
#include <Inventor/nodes/SoSwitch.h>
#include <Mod/Assembly/App/AssemblyObject.h>
#include <Mod/Assembly/App/ReviewNote.h>
#include <Mod/Assembly/Gui/SolverRefreshSession.h>
#include <Mod/Assembly/Gui/ViewProviderAssembly.h>
#include <Mod/Assembly/Gui/ViewProviderReviewNote.h>
#include <Mod/Part/App/FeaturePartBox.h>
#include <src/App/InitApplication.h>
#include <src/TimeScale.h>

namespace Assembly
{
// Reuse the solver's existing test friendship to provide known cache values.
class AssemblyObjectTest
{
public:
    static void setDegreesOfFreedom(AssemblyObject& object, int value)
    {
        object.solveResultAvailable = true;
        object.lastSolveResult = SolveResult::Success;
        object.lastDoF = value;
        object.lastHasRedundancies = false;
        object.lastHasMalformedConstraints = false;
        object.updateSolveStatus();
    }
};
}

TEST(AssemblySolverRefreshTest, coalescesAndCancelsPendingRequests)
{
    AssemblyGui::SolverRefreshSession session("Document", "Assembly");
    EXPECT_EQ(session.documentName, "Document");
    EXPECT_EQ(session.objectName, "Assembly");
    std::function<void()> queued;
    int latest = 0;
    int presented = 0;
    const auto request = [&](int state) {
        latest = state;
        if (session.request()) {
            EXPECT_FALSE(queued);
            queued = [&]() {
                if (session.consume()) {
                    presented = latest;
                }
            };
        }
    };

    EXPECT_FALSE(session.pending());
    request(1);
    request(2);
    ASSERT_TRUE(queued);
    EXPECT_TRUE(session.pending());
    queued();
    queued = {};
    EXPECT_EQ(presented, 2);
    EXPECT_FALSE(session.pending());
    EXPECT_FALSE(session.consume());

    request(3);
    ASSERT_TRUE(queued);
    session.cancel();
    EXPECT_FALSE(session.pending());
    queued();
    EXPECT_EQ(presented, 2);
    EXPECT_FALSE(session.request());
}

TEST(AssemblySolverRefreshTest, deliveryWithoutTheGuiApplicationShowsNothing)
{
    if (Gui::Application::Instance) {
        GTEST_SKIP() << "the GUI application already exists in this process";
    }
    const auto session
        = std::make_shared<AssemblyGui::SolverRefreshSession>("Document", "Assembly");
    AssemblyGui::ViewProviderAssembly::deliverSolverRefresh(session);
    ASSERT_TRUE(session->request());
    AssemblyGui::ViewProviderAssembly::deliverSolverRefresh(session);
    EXPECT_TRUE(session->pending());
}

class AssemblyDragGuiTest: public ::testing::Test
{
protected:
    static void SetUpTestSuite()
    {
        static int argc = 1;
        static char name[] = "AssemblyDragGui_tests_run";
        static char* argv[] = {name, nullptr};
        new QApplication(argc, argv);
        tests::initApplication();
        Gui::Application::initApplication();
        Gui::Application::initOpenInventor();
        new Gui::Application(true);
        Base::Interpreter().runString("import Part, Material, AssemblyApp, AssemblyGui");
    }

    void SetUp() override
    {
        App::DocumentInitFlags flags;
        flags.createView = false;
        document = App::GetApplication().newDocument("DragExit", "Drag exit", flags);
        guiDocument = Gui::Application::Instance->getDocument(document);
        ASSERT_NE(guiDocument, nullptr);
        assembly = document->addObject<Assembly::AssemblyObject>("Assembly");
        part = assembly->addObject<Part::Box>("DraggedBox");
    }

    void TearDown() override
    {
        App::GetApplication().closeDocument("DragExit");
    }

    class DragViewProvider: public AssemblyGui::ViewProviderAssembly
    {
    public:
        explicit DragViewProvider(Gui::Document* document) { pcDocument = document; }
    };

    bool ensureTaskPanel()
    {
        Base::Interpreter().runString("import FreeCAD as App, FreeCADGui as Gui");
        if (!Gui::getMainWindow()) {
            new Gui::MainWindow;
        }
        if (!Gui::Control().taskPanel()) {
            auto* manager = Gui::DockWindowManager::instance();
            auto* tasks = manager->findRegisteredDockWindow("Std_TaskView");
            if (!tasks || !manager->addDockWindow("Tasks", tasks, Qt::RightDockWidgetArea)) {
                return false;
            }
        }
        return Gui::Control().taskPanel() != nullptr;
    }

    void startMove(DragViewProvider& provider)
    {
        provider.attach(assembly);
        // A placeholder edit node is enough: no rendered view or mouse events.
        provider.asmDraggerSwitch = new SoSwitch;
        provider.asmDraggerSwitch->ref();
        provider.getRoot()->addChild(provider.asmDraggerSwitch);
        assembly->saveDragState();
        guiDocument->openCommand("Move part");
        provider.partMoving = true;
        provider.canStartDragging = true;
        part->Placement.setValue(Base::Placement(Base::Vector3d(12, 3, 4), Base::Rotation()));
        ASSERT_TRUE(document->hasPendingTransaction());
    }

    void finishMove()
    {
        // Permit assertion failures on the pre-fix tree to clean up normally.
        assembly->postDrag(true);
        if (document->hasPendingTransaction()) {
            guiDocument->abortCommand();
        }
        assembly->finishDrag();
    }

    App::Document* document = nullptr;
    Gui::Document* guiDocument = nullptr;
    Assembly::AssemblyObject* assembly = nullptr;
    Part::Box* part = nullptr;
};

TEST_F(AssemblyDragGuiTest, leavingEditRejectsActiveDrag)
{
    const auto original = part->Placement.getValue();
    DragViewProvider provider(guiDocument);
    startMove(provider);

    provider.unsetEdit(Gui::ViewProvider::Default);

    EXPECT_TRUE(part->Placement.getValue().isSame(original));
    EXPECT_FALSE(document->hasPendingTransaction());
    EXPECT_FALSE(provider.partMoving);
    EXPECT_FALSE(provider.canStartDragging);
    finishMove();
}

TEST_F(AssemblyDragGuiTest, dragNotificationFailureStillAbortsCommand)
{
    const auto original = part->Placement.getValue();
    DragViewProvider provider(guiDocument);
    startMove(provider);
    auto connection = assembly->signalSolverUpdate.connect([] {
        throw std::runtime_error("drag completion observer failure");
    });

    EXPECT_THROW(provider.endMove(true), std::runtime_error);

    connection.disconnect();
    provider.unsetDragger();
    EXPECT_TRUE(part->Placement.getValue().isSame(original));
    EXPECT_FALSE(document->hasPendingTransaction());
    EXPECT_FALSE(provider.partMoving);
    EXPECT_FALSE(provider.canStartDragging);
    finishMove();
}

// A queued refresh may arrive after its document, its assembly or its edit
// session is gone. It must then leave the request alone and touch no view.
TEST_F(AssemblyDragGuiTest, solverRefreshSkipsMissingTargets)
{
    const auto staysPending = [](const char* documentName, const char* objectName) {
        const auto session
            = std::make_shared<AssemblyGui::SolverRefreshSession>(documentName, objectName);
        EXPECT_TRUE(session->request());
        AssemblyGui::ViewProviderAssembly::deliverSolverRefresh(session);
        return session->pending();
    };
    ASSERT_NE(
        freecad_cast<AssemblyGui::ViewProviderAssembly*>(guiDocument->getViewProvider(assembly)),
        nullptr);

    EXPECT_TRUE(staysPending("ClosedDocument", "Assembly"));
    EXPECT_TRUE(staysPending("DragExit", "DeletedAssembly"));
    EXPECT_TRUE(staysPending("DragExit", part->getNameInDocument()));
    EXPECT_TRUE(staysPending("DragExit", assembly->getNameInDocument()));
}

TEST_F(AssemblyDragGuiTest, solverPanelRefreshesLatestStateOnlyDuringEdit)
{
    using namespace std::chrono_literals;
    ASSERT_TRUE(ensureTaskPanel());
    auto preferences = App::GetApplication().GetParameterGroupByPath(
        "User parameter:BaseApp/Preferences/Mod/Assembly");
    const bool solveOnRecompute = preferences->GetBool("SolveOnRecompute", true);
    preferences->SetBool("SolveOnRecompute", false);
    auto restorePreference = Base::ScopeGuard([&] {
        preferences->SetBool("SolveOnRecompute", solveOnRecompute);
    });

    App::DocumentInitFlags flags;
    flags.createView = false;
    auto* panelDocument = App::GetApplication().newDocument("SolverPanel", "Solver panel", flags);
    auto close = Base::ScopeGuard([] { App::GetApplication().closeDocument("SolverPanel"); });
    auto* guiDoc = Gui::Application::Instance->getDocument(panelDocument);
    ASSERT_NE(guiDoc, nullptr);
    auto* view = dynamic_cast<Gui::View3DInventor*>(
        guiDoc->createView(Gui::View3DInventor::getClassTypeId()));
    ASSERT_NE(view, nullptr);
    Gui::getMainWindow()->setActiveWindow(view);
    Gui::Application::Instance->setActiveDocument(guiDoc);
    auto* object = panelDocument->addObject<Assembly::AssemblyObject>("Assembly");
    object->addObject<Part::Box>("Component");
    panelDocument->recompute();
    ASSERT_FALSE(object->isEmpty());
    auto* provider = freecad_cast<AssemblyGui::ViewProviderAssembly*>(guiDoc->getViewProvider(object));
    ASSERT_NE(provider, nullptr);
    auto* lane = panelDocument->executionLane();
    ASSERT_NE(lane, nullptr);
    const auto guiThread = std::this_thread::get_id();
    ASSERT_NE(lane->ownerThreadId(), guiThread);

    std::vector<QString> messages;
    QPointer<QEventLoop> messageLoop;
    // Connected before the panel, so a wrong-thread delivery fails safely before
    // a widget is accessed. The real panel receives every valid GUI delivery.
    fastsignals::scoped_connection observer = provider->signalSetUp.connect(
        [&](const QString&, const QString& text, const QString&, const QString&) {
            if (std::this_thread::get_id() != guiThread) {
                throw std::runtime_error("solver panel update outside the GUI thread");
            }
            messages.push_back(text);
            // The loop ends after this delivery, so the panel has shown it too.
            if (messageLoop) {
                messageLoop->quit();
            }
        });

    const auto publish = [&](std::vector<int> values) {
        auto done = lane->postToOwner([object, values = std::move(values)] {
            for (int value : values) {
                Assembly::AssemblyObjectTest::setDegreesOfFreedom(*object, value);
            }
        });
        std::optional<Base::PyGILStateRelease> release;
        if (Py_IsInitialized() && PyGILState_Check()) {
            release.emplace();
        }
        if (done.wait_for(tests::scaledTimeout(5s)) != std::future_status::ready) {
            throw std::runtime_error("solver update did not finish on the document thread");
        }
        done.get();
    };
    ASSERT_NO_THROW(publish({0}));
    ASSERT_TRUE(guiDoc->setEdit(provider));
    auto endEdit = Base::ScopeGuard([&] {
        if (provider->isInEditMode()) {
            guiDoc->resetEdit();
        }
    });
    ASSERT_TRUE(provider->isInEditMode());
    auto* taskView = Gui::Control().taskPanel();
    ASSERT_NE(taskView, nullptr);
    QPointer<QLabel> label = taskView->findChild<QLabel*>(QStringLiteral("labelStatus"));
    ASSERT_TRUE(label);
    const auto drainEvents = [] {
        QCoreApplication::sendPostedEvents(nullptr, QEvent::MetaCall);
        QCoreApplication::processEvents();
    };
    const auto waitForMessage = [&] {
        if (!messages.empty()) {
            return true;
        }
        QEventLoop loop;
        QTimer limit;
        limit.setSingleShot(true);
        QObject::connect(&limit, &QTimer::timeout, &loop, [&loop] {
            ADD_FAILURE() << "no solver panel update arrived";
            loop.quit();
        });
        limit.start(tests::scaledTimeout(5s));
        messageLoop = &loop;
        loop.exec();
        return !messages.empty();
    };
    ASSERT_TRUE(waitForMessage());
    EXPECT_EQ(label->property("state").toString(), QStringLiteral("fully_constrained"));
    const auto initialText = label->text();
    messages.clear();

    ASSERT_NO_THROW(publish({2, 5}));
    EXPECT_TRUE(messages.empty());
    EXPECT_EQ(label->text(), initialText);
    ASSERT_TRUE(waitForMessage());
    drainEvents();
    ASSERT_EQ(messages.size(), 1U);
    EXPECT_EQ(label->text(), messages.front());
    EXPECT_EQ(label->property("state").toString(), QStringLiteral("under_constrained"));
    auto* link = taskView->findChild<QLabel*>(QStringLiteral("labelStatusLink"));
    ASSERT_NE(link, nullptr);
    EXPECT_EQ(link->text(), QCoreApplication::translate(
        "AssemblyGui::ViewProviderAssembly", "%n Degrees of Freedom", nullptr, 5));

    ASSERT_NO_THROW(publish({3}));
    guiDoc->resetEdit();
    EXPECT_FALSE(provider->isInEditMode());
    ASSERT_NO_THROW(publish({4}));
    drainEvents();
    QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    drainEvents();
    EXPECT_EQ(messages.size(), 1U);
    EXPECT_FALSE(label);
}

class ClosingAssemblyView: public Gui::View3DInventor
{
public:
    using Gui::View3DInventor::View3DInventor;
    using Gui::MDIView::markDeleting;
};

TEST_F(AssemblyDragGuiTest, editCleanupDisconnectsWithoutActiveView)
{
    ASSERT_TRUE(ensureTaskPanel());
    auto* view = new ClosingAssemblyView(guiDocument, nullptr);
    ASSERT_NE(view, nullptr);
    Gui::getMainWindow()->setActiveWindow(view);
    Gui::Application::Instance->setActiveDocument(guiDocument);
    document->recompute();
    auto* provider = freecad_cast<AssemblyGui::ViewProviderAssembly*>(guiDocument->getViewProvider(assembly));
    ASSERT_NE(provider, nullptr);
    const auto initialSlots = guiDocument->signalActivatedViewProvider.num_slots();
    ASSERT_TRUE(guiDocument->setEdit(provider));
    EXPECT_EQ(guiDocument->signalActivatedViewProvider.num_slots(), initialSlots + 1);
    QPointer<QLabel> label = Gui::Control().taskPanel()->findChild<QLabel*>(QStringLiteral("labelStatus"));
    ASSERT_TRUE(label);
    view->markDeleting();
    EXPECT_EQ(guiDocument->getActiveView(), nullptr);
    guiDocument->resetEdit();
    EXPECT_EQ(guiDocument->signalActivatedViewProvider.num_slots(), initialSlots);
    QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    EXPECT_FALSE(label);
}

TEST_F(AssemblyDragGuiTest, destructionDisconnectsActivationObserver)
{
    ASSERT_TRUE(ensureTaskPanel());
    auto* view = dynamic_cast<Gui::View3DInventor*>(
        guiDocument->createView(Gui::View3DInventor::getClassTypeId()));
    ASSERT_NE(view, nullptr);
    Gui::getMainWindow()->setActiveWindow(view);
    Gui::Application::Instance->setActiveDocument(guiDocument);
    document->recompute();
    const auto initialSlots = guiDocument->signalActivatedViewProvider.num_slots();
    {
        DragViewProvider provider(guiDocument);
        provider.attach(assembly);
        ASSERT_TRUE(provider.setEdit(Gui::ViewProvider::Default));
        EXPECT_EQ(guiDocument->signalActivatedViewProvider.num_slots(), initialSlots + 1);
        provider.unsetDragger();
    }
    EXPECT_EQ(guiDocument->signalActivatedViewProvider.num_slots(), initialSlots);
}

namespace
{

class AnnotationLabelDragAccessor: public Gui::ViewProviderAnnotationLabel
{
public:
    static void finishDrag(Gui::ViewProviderAnnotationLabel& vp, const DragState& state)
    {
        auto fn = &AnnotationLabelDragAccessor::onLabelDragFinished;
        (vp.*fn)(state);
    }
};

class ReviewNoteProbeViewProvider: public AssemblyGui::ViewProviderReviewNote
{
public:
    explicit ReviewNoteProbeViewProvider(Gui::Document* document) { pcDocument = document; }

    using DragState = Gui::ViewProviderAnnotationLabel::DragState;

    void callSetLeaderCoords(const Base::Vector3d& textPosition) { setLeaderCoords(textPosition); }

    void callOnLabelDragFinished(const Base::Vector3d& textPosition)
    {
        DragState state;
        state.currentTextPosition = textPosition;
        AnnotationLabelDragAccessor::finishDrag(*this, state);
    }

    void callPreviewTextPosition(DragState& state, const Base::Vector3d& textPosition)
    {
        previewTextPosition(state, textPosition);
    }

    SbVec3f coinTranslation() const
    {
        return pTextTranslation ? pTextTranslation->translation.getValue() : SbVec3f(0.0f, 0.0f, 0.0f);
    }

    std::vector<SbVec3f> coinCoords() const
    {
        std::vector<SbVec3f> result;
        if (!pCoords) {
            return result;
        }
        const int count = pCoords->point.getNum();
        for (int i = 0; i < count; ++i) {
            result.push_back(pCoords->point[i]);
        }
        return result;
    }

    SoCoordinate3* coordsNode() const { return pCoords; }

    Gui::TranslateManip* detachTranslationNode()
    {
        Gui::TranslateManip* saved = pTextTranslation;
        pTextTranslation = nullptr;
        return saved;
    }

    void restoreTranslationNode(Gui::TranslateManip* saved) { pTextTranslation = saved; }

    SoCoordinate3* detachCoordsNode()
    {
        SoCoordinate3* saved = pCoords;
        pCoords = nullptr;
        return saved;
    }

    void restoreCoordsNode(SoCoordinate3* saved) { pCoords = saved; }
};

void expectVec3fNear(const SbVec3f& actual, const SbVec3f& expected, float tol = 1e-4f)
{
    EXPECT_NEAR(actual[0], expected[0], tol);
    EXPECT_NEAR(actual[1], expected[1], tol);
    EXPECT_NEAR(actual[2], expected[2], tol);
}

void expectVectorNear(const Base::Vector3d& actual, const Base::Vector3d& expected, double tol = 1e-6)
{
    EXPECT_NEAR(actual.x, expected.x, tol);
    EXPECT_NEAR(actual.y, expected.y, tol);
    EXPECT_NEAR(actual.z, expected.z, tol);
}

void expectCoordsNear(const std::vector<SbVec3f>& actual, const std::vector<SbVec3f>& expected)
{
    ASSERT_EQ(actual.size(), expected.size());
    for (std::size_t i = 0; i < actual.size(); ++i) {
        expectVec3fNear(actual[i], expected[i]);
    }
}

bool setReviewNoteThrowAfterCoordsHook(int count)
{
    Base::PyGILStateLocker lock;
    PyObject* module = PyImport_ImportModule("AssemblyGui");
    if (!module) {
        PyErr_Clear();
        return false;
    }
    PyObject* fn = PyObject_GetAttrString(module, "setReviewNoteTestInjectThrowAfterCoords");
    Py_DECREF(module);
    if (!fn) {
        PyErr_Clear();
        return false;
    }
    PyObject* res = PyObject_CallFunction(fn, "i", count);
    Py_DECREF(fn);
    if (!res) {
        PyErr_Clear();
        return false;
    }
    Py_DECREF(res);
    return true;
}

void resetReviewNoteHooks()
{
    Base::PyGILStateLocker lock;
    PyObject* module = PyImport_ImportModule("AssemblyGui");
    if (!module) {
        PyErr_Clear();
        return;
    }
    PyObject* fn = PyObject_GetAttrString(module, "resetReviewNoteTestHooks");
    Py_DECREF(module);
    if (!fn) {
        PyErr_Clear();
        return;
    }
    PyObject* res = PyObject_CallNoArgs(fn);
    Py_DECREF(fn);
    Py_XDECREF(res);
    if (PyErr_Occurred()) {
        PyErr_Clear();
    }
}

}  // namespace

TEST_F(AssemblyDragGuiTest, reviewNoteDirectCallersRollBackCoinAndPropertiesOnException)
{
    auto resetGuard = Base::ScopeGuard([] { resetReviewNoteHooks(); });
    auto* note = document->addObject<Assembly::ReviewNote>("ReviewNoteDirect");
    ASSERT_NE(note, nullptr);
    note->TextPosition.setValue(Base::Vector3d(40.0, 0.0, 0.0));

    ReviewNoteProbeViewProvider provider(guiDocument);
    provider.attach(note);
    provider.callOnLabelDragFinished(Base::Vector3d(40.0, 0.0, 0.0));

    const SbVec3f oldTrans = provider.coinTranslation();
    const std::vector<SbVec3f> oldCoords = provider.coinCoords();
    const Base::Vector3d oldHalf = provider.LeaderHalfExtent.getValue();
    const Base::Vector3d oldEnd = provider.LeaderEnd.getValue();
    ASSERT_EQ(oldCoords.size(), 2U);
    expectVec3fNear(oldTrans, SbVec3f(40.0f, 0.0f, 0.0f));
    expectVec3fNear(oldCoords[1], SbVec3f(oldEnd.x, oldEnd.y, oldEnd.z));

    ASSERT_TRUE(setReviewNoteThrowAfterCoordsHook(1));
    EXPECT_THROW(provider.callSetLeaderCoords(Base::Vector3d(60.0, 15.0, 0.0)), Base::RuntimeError);
    expectVec3fNear(provider.coinTranslation(), oldTrans);
    expectCoordsNear(provider.coinCoords(), oldCoords);
    expectVectorNear(provider.LeaderHalfExtent.getValue(), oldHalf);
    expectVectorNear(provider.LeaderEnd.getValue(), oldEnd);

    ASSERT_TRUE(setReviewNoteThrowAfterCoordsHook(1));
    EXPECT_THROW(
        provider.callOnLabelDragFinished(Base::Vector3d(65.0, -10.0, 0.0)), Base::RuntimeError);
    expectVec3fNear(provider.coinTranslation(), oldTrans);
    expectCoordsNear(provider.coinCoords(), oldCoords);
    expectVectorNear(provider.LeaderHalfExtent.getValue(), oldHalf);
    expectVectorNear(provider.LeaderEnd.getValue(), oldEnd);

    ReviewNoteProbeViewProvider::DragState dragState;
    dragState.currentTextPosition = Base::Vector3d(40.0, 0.0, 0.0);
    ASSERT_TRUE(setReviewNoteThrowAfterCoordsHook(1));
    EXPECT_THROW(
        provider.callPreviewTextPosition(dragState, Base::Vector3d(70.0, 20.0, 0.0)),
        Base::RuntimeError);
    expectVectorNear(dragState.currentTextPosition, Base::Vector3d(40.0, 0.0, 0.0));
    expectVec3fNear(provider.coinTranslation(), oldTrans);
    expectCoordsNear(provider.coinCoords(), oldCoords);
    expectVectorNear(provider.LeaderHalfExtent.getValue(), oldHalf);
    expectVectorNear(provider.LeaderEnd.getValue(), oldEnd);

    // Clearing the hook lets drag preview apply cleanly.
    resetReviewNoteHooks();
    const Base::Vector3d targetPos(70.0, 20.0, 0.0);
    ASSERT_NO_THROW(provider.callPreviewTextPosition(dragState, targetPos));
    expectVectorNear(dragState.currentTextPosition, targetPos);
    expectVec3fNear(provider.coinTranslation(), SbVec3f(70.0f, 20.0f, 0.0f));
    const Base::Vector3d newEnd = provider.LeaderEnd.getValue();
    EXPECT_FALSE(newEnd.IsEqual(oldEnd, 1e-3));
    const std::vector<SbVec3f> newCoords = provider.coinCoords();
    ASSERT_EQ(newCoords.size(), 2U);
    expectVec3fNear(newCoords[0], SbVec3f(0.0f, 0.0f, 0.0f));
    expectVec3fNear(newCoords[1], SbVec3f(newEnd.x, newEnd.y, newEnd.z));
}

TEST_F(AssemblyDragGuiTest, reviewNotePropertyObserverExceptionRollsBackFrame)
{
    auto resetGuard = Base::ScopeGuard([] { resetReviewNoteHooks(); });
    auto* note = document->addObject<Assembly::ReviewNote>("ReviewNoteObserver");
    ASSERT_NE(note, nullptr);
    note->TextPosition.setValue(Base::Vector3d(35.0, 5.0, 0.0));

    ReviewNoteProbeViewProvider provider(guiDocument);
    provider.attach(note);
    provider.callOnLabelDragFinished(Base::Vector3d(35.0, 5.0, 0.0));

    // Set a distinct prior LeaderHalfExtent (without triggering refreshLeader) so the
    // failing apply genuinely writes a new LeaderHalfExtent before LeaderEnd throws.
    const Base::Vector3d distinctOldHalf(1.25, 0.75, 0.0);
    provider.LeaderHalfExtent.setValue(distinctOldHalf);
    const SbVec3f oldTrans = provider.coinTranslation();
    const std::vector<SbVec3f> oldCoords = provider.coinCoords();
    const Base::Vector3d oldHalf = provider.LeaderHalfExtent.getValue();
    const Base::Vector3d oldEnd = provider.LeaderEnd.getValue();
    ASSERT_EQ(oldCoords.size(), 2U);
    ASSERT_TRUE(oldHalf.IsEqual(distinctOldHalf, 1e-9));

    // 1) One-shot observer throws on LeaderHalfExtent.
    {
        bool throwOnce = true;
        fastsignals::scoped_connection conn
            = Gui::Application::Instance->signalChangedObject.connect(
                [&](const Gui::ViewProvider& vp, const App::Property& prop) {
                    if (&vp == &provider && &prop == &provider.LeaderHalfExtent && throwOnce) {
                        throwOnce = false;
                        throw std::runtime_error("observer failure on LeaderHalfExtent");
                    }
                });
        EXPECT_THROW(
            provider.callOnLabelDragFinished(Base::Vector3d(80.0, 25.0, 0.0)), std::runtime_error);
    }
    expectVec3fNear(provider.coinTranslation(), oldTrans);
    expectCoordsNear(provider.coinCoords(), oldCoords);
    expectVectorNear(provider.LeaderHalfExtent.getValue(), oldHalf);
    expectVectorNear(provider.LeaderEnd.getValue(), oldEnd);

    // 2) One-shot observer throws on LeaderEnd after LeaderHalfExtent was updated.
    {
        bool throwOnce = true;
        Base::Vector3d observedNewHalf;
        fastsignals::scoped_connection conn
            = Gui::Application::Instance->signalChangedObject.connect(
                [&](const Gui::ViewProvider& vp, const App::Property& prop) {
                    if (&vp == &provider && &prop == &provider.LeaderEnd && throwOnce) {
                        throwOnce = false;
                        observedNewHalf = provider.LeaderHalfExtent.getValue();
                        throw std::runtime_error("observer failure on LeaderEnd");
                    }
                });
        EXPECT_THROW(
            provider.callOnLabelDragFinished(Base::Vector3d(85.0, -20.0, 0.0)), std::runtime_error);
        EXPECT_FALSE(observedNewHalf.IsEqual(oldHalf, 1e-6));
    }
    expectVec3fNear(provider.coinTranslation(), oldTrans);
    expectCoordsNear(provider.coinCoords(), oldCoords);
    expectVectorNear(provider.LeaderHalfExtent.getValue(), oldHalf);
    expectVectorNear(provider.LeaderEnd.getValue(), oldEnd);

    // 3) Persistent observer throws even during rollback: must not terminate and must
    //    still restore Coin state and property values.
    {
        fastsignals::scoped_connection conn
            = Gui::Application::Instance->signalChangedObject.connect(
                [&](const Gui::ViewProvider& vp, const App::Property& prop) {
                    if (&vp == &provider
                        && (&prop == &provider.LeaderHalfExtent || &prop == &provider.LeaderEnd)) {
                        throw std::runtime_error("persistent observer failure");
                    }
                });
        EXPECT_THROW(
            provider.callOnLabelDragFinished(Base::Vector3d(90.0, 12.0, 0.0)), std::runtime_error);
    }
    expectVec3fNear(provider.coinTranslation(), oldTrans);
    expectCoordsNear(provider.coinCoords(), oldCoords);
    expectVectorNear(provider.LeaderHalfExtent.getValue(), oldHalf);
    expectVectorNear(provider.LeaderEnd.getValue(), oldEnd);

    // 4) Cold-start (1-point) and empty (0-point) SoCoordinate3 rollback preserves exact count.
    for (int initialCount : {1, 0}) {
        provider.coordsNode()->point.setNum(initialCount);
        if (initialCount == 1) {
            provider.coordsNode()->point.set1Value(0, SbVec3f(1.0f, 2.0f, 3.0f));
        }
        const std::vector<SbVec3f> expectedCoords = provider.coinCoords();
        bool throwOnce = true;
        fastsignals::scoped_connection conn
            = Gui::Application::Instance->signalChangedObject.connect(
                [&](const Gui::ViewProvider& vp, const App::Property& prop) {
                    if (&vp == &provider && &prop == &provider.LeaderEnd && throwOnce) {
                        throwOnce = false;
                        throw std::runtime_error("cold-start observer failure");
                    }
                });
        EXPECT_THROW(
            provider.callOnLabelDragFinished(Base::Vector3d(95.0, 8.0, 0.0)), std::runtime_error);
        expectCoordsNear(provider.coinCoords(), expectedCoords);
        expectVec3fNear(provider.coinTranslation(), oldTrans);
        expectVectorNear(provider.LeaderHalfExtent.getValue(), oldHalf);
        expectVectorNear(provider.LeaderEnd.getValue(), oldEnd);
    }

    // 5) Defensive null-node paths (pTextTranslation / pCoords absent) still roll back safely.
    {
        auto* savedTrans = provider.detachTranslationNode();
        auto* savedCoords = provider.detachCoordsNode();
        auto restoreNodes = Base::ScopeGuard([&] {
            provider.restoreTranslationNode(savedTrans);
            provider.restoreCoordsNode(savedCoords);
        });
        ReviewNoteProbeViewProvider::DragState state;
        state.currentTextPosition = Base::Vector3d(35.0, 5.0, 0.0);
        bool throwOnce = true;
        fastsignals::scoped_connection conn
            = Gui::Application::Instance->signalChangedObject.connect(
                [&](const Gui::ViewProvider& vp, const App::Property& prop) {
                    if (&vp == &provider && &prop == &provider.LeaderEnd && throwOnce) {
                        throwOnce = false;
                        throw std::runtime_error("null-node observer failure");
                    }
                });
        EXPECT_THROW(
            provider.callPreviewTextPosition(state, Base::Vector3d(50.0, 10.0, 0.0)),
            std::runtime_error);
        expectVectorNear(state.currentTextPosition, Base::Vector3d(35.0, 5.0, 0.0));
        expectVectorNear(provider.LeaderHalfExtent.getValue(), oldHalf);
        expectVectorNear(provider.LeaderEnd.getValue(), oldEnd);

        throwOnce = true;
        EXPECT_THROW(
            provider.callOnLabelDragFinished(Base::Vector3d(52.0, 11.0, 0.0)), std::runtime_error);
        expectVectorNear(provider.LeaderHalfExtent.getValue(), oldHalf);
        expectVectorNear(provider.LeaderEnd.getValue(), oldEnd);
    }

    // 6) Clean apply after observers disconnect updates Coin nodes and properties together.
    const Base::Vector3d finalPos(88.0, -16.0, 0.0);
    ASSERT_NO_THROW(provider.callOnLabelDragFinished(finalPos));
    expectVec3fNear(provider.coinTranslation(), SbVec3f(88.0f, -16.0f, 0.0f));
    const Base::Vector3d finalEnd = provider.LeaderEnd.getValue();
    EXPECT_FALSE(finalEnd.IsEqual(oldEnd, 1e-3));
    EXPECT_FALSE(provider.LeaderHalfExtent.getValue().IsEqual(oldHalf, 1e-6));
    const std::vector<SbVec3f> finalCoords = provider.coinCoords();
    ASSERT_EQ(finalCoords.size(), 2U);
    expectVec3fNear(finalCoords[0], SbVec3f(0.0f, 0.0f, 0.0f));
    expectVec3fNear(finalCoords[1], SbVec3f(finalEnd.x, finalEnd.y, finalEnd.z));
}

int main(int argc, char** argv)
{
    if (qgetenv("QT_QPA_PLATFORM").isEmpty()) {
        qputenv("QT_QPA_PLATFORM", "offscreen");
    }
    ::testing::InitGoogleTest(&argc, argv);
    const int result = RUN_ALL_TESTS();
    AssemblyGui::Test::saveCoverage();
    // Avoid FreeCAD/Qt static teardown after the lifecycle assertions finish.
    _Exit(result);
}

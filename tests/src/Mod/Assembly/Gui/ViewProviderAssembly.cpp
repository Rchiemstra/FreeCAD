// SPDX-License-Identifier: LGPL-2.1-or-later

#include <gtest/gtest.h>

#include "TestCoverage.h"

#include <cstdlib>
#include <functional>
#include <memory>
#include <stdexcept>
#include <QApplication>
#include <App/Document.h>
#include <Base/Interpreter.h>
#include <Gui/Application.h>
#include <Gui/Document.h>
#include <Inventor/nodes/SoSeparator.h>
#include <Inventor/nodes/SoSwitch.h>
#include <Mod/Assembly/App/AssemblyObject.h>
#include <Mod/Assembly/Gui/SolverRefreshSession.h>
#include <Mod/Assembly/Gui/ViewProviderAssembly.h>
#include <Mod/Part/App/FeaturePartBox.h>
#include <src/App/InitApplication.h>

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

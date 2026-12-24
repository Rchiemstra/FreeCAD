// SPDX-License-Identifier: LGPL-2.1-or-later

#include <gtest/gtest.h>

#include <QApplication>

#include <src/App/InitApplication.h>

#include <App/Application.h>
#include <App/Document.h>
#include <App/DocumentObject.h>
#include <App/FeatureTest.h>
#include <App/MutationClassification.h>
#include <Base/Exception.h>
#include <Base/Interpreter.h>
#include <Base/Tools.h>
#include <Gui/Application.h>
#include <Gui/Control.h>
#include <Gui/DockWindowManager.h>
#include <Gui/Document.h>
#include <Gui/DocumentExecutionIngress.h>
#include <Gui/MainWindow.h>
#include <Gui/MDIView.h>
#include <Gui/ViewProviderDocumentObject.h>

#include <atomic>
#include <string>
#include <string_view>
#include <thread>

namespace
{

class PropertyMutationFrameStateGuiTest: public ::testing::Test
{
protected:
    static void SetUpTestSuite()
    {
        if (!QApplication::instance()) {
            static int argc = 1;
            static char name[] = "PropertyMutationFrameStateGui";
            static char* argv[] = {name, nullptr};
            new QApplication(argc, argv);
        }
        tests::initApplication();
        if (!Gui::Application::Instance) {
            Gui::Application::initApplication();
            Gui::Application::initOpenInventor();
            new Gui::Application(true);
        }
    }

    void SetUp() override
    {
        App::DocumentInitFlags flags;
        flags.createView = false;
        _docName = App::GetApplication().getUniqueDocumentName("GuiFrameState");
        _document = App::GetApplication().newDocument(_docName.c_str(), "testUser", flags);
        ASSERT_NE(_document, nullptr);
        _guiDocument = Gui::Application::Instance->getDocument(_document);
        ASSERT_NE(_guiDocument, nullptr);
        _object = _document->addObject(
            "App::FeaturePython",
            "Target",
            true,
            "Gui::ViewProviderFeaturePython"
        );
        ASSERT_NE(_object, nullptr);
        _provider = dynamic_cast<Gui::ViewProviderDocumentObject*>(
            _guiDocument->getViewProvider(_object)
        );
        ASSERT_NE(_provider, nullptr);
    }

    void TearDown() override
    {
        if (_document && _docName.size() > 0
            && App::GetApplication().getDocument(_docName.c_str()) == _document) {
            App::GetApplication().closeDocument(_docName.c_str());
        }
        _provider = nullptr;
        _object = nullptr;
        _guiDocument = nullptr;
        _document = nullptr;
    }

    void expectWorkbenchEditAdmissionRefused(const char* guiModule,
                                             const char* testModule,
                                             const char* testClass,
                                             const char* testMethod,
                                             std::string_view propertyName,
                                             std::string_view objectPrefix,
                                             const char* setup = "_edit_guard_case.setUp()")
    {
        auto& interpreter = Base::Interpreter();
        const auto availability = std::string("import importlib.util\n")
            + "available = 'yes' if importlib.util.find_spec('" + guiModule
            + "') and importlib.util.find_spec('" + testModule + "') else 'no'\n";
        if (interpreter.runStringWithKey(availability.c_str(), "available") != "yes") {
            GTEST_SKIP() << guiModule << " is not built";
        }
        interpreter.runString("import FreeCAD as App, FreeCADGui as Gui");
        if (!Gui::getMainWindow()) {
            new Gui::MainWindow;
        }
        if (!Gui::Control().taskPanel()) {
            auto* manager = Gui::DockWindowManager::instance();
            auto* tasks = manager->findRegisteredDockWindow("Std_TaskView");
            ASSERT_NE(tasks, nullptr);
            ASSERT_NE(manager->addDockWindow("Tasks", tasks, Qt::RightDockWidgetArea), nullptr);
        }
        const auto create = std::string("import ") + testModule + "\n"
            + "_edit_guard_case = " + testModule + "." + testClass + "('" + testMethod + "')\n";
        ASSERT_NO_THROW(interpreter.runString(create.c_str()));
        auto cleanup = Base::ScopeGuard([&] {
            try {
                interpreter.runString(
                    "try:\n    if hasattr(_edit_guard_case, 'doc'):\n        _edit_guard_case.tearDown()\n"
                    "finally:\n    _edit_guard_case.doCleanups()\n    del _edit_guard_case\n");
            }
            catch (const Base::Exception& error) {
                ADD_FAILURE() << error.what();
            }
            catch (const std::exception& error) {
                ADD_FAILURE() << error.what();
            }
        });
        try {
            interpreter.runString(setup);
        }
        catch (const Base::Exception& error) {
            FAIL() << error.what();
        }
        const auto name = interpreter.runStringWithKey(
            "document_name = _edit_guard_case.doc.Name", "document_name");
        auto* document = App::GetApplication().getDocument(name.c_str());
        ASSERT_NE(document, nullptr);
        auto* guiDocument = Gui::Application::Instance->getDocument(document);
        ASSERT_NE(guiDocument, nullptr);
        Gui::Application::Instance->setActiveDocument(guiDocument);
        if (auto* view = guiDocument->getActiveView()) {
            Gui::getMainWindow()->setActiveWindow(view);
        }

        std::atomic<unsigned> observed {0};
        std::atomic<unsigned> refused {0};
        fastsignals::scoped_connection observer = App::GetApplication().signalBeforeChangeObject.connect(
            [&](const App::DocumentObject& object, const App::Property& property) {
                const auto* objectName = object.getNameInDocument();
                const auto* propName = property.getName();
                if (object.getDocument() != document || !objectName || !propName
                    || propertyName != propName || !std::string_view(objectName).starts_with(objectPrefix)) {
                    return;
                }
                ++observed;
                try {
                    App::beginAtomicPresentationMutationTarget(*document);
                    // This is an admission probe only. If a guard is missing,
                    // release the admitted target immediately without mutating it.
                    App::endAtomicPresentationMutationTarget(*document);
                }
                catch (const Base::RuntimeError& error) {
                    if (std::string_view(error.what()).find("property setter is active")
                        != std::string_view::npos) {
                        ++refused;
                    }
                }
            });
        const auto run = std::string("_edit_guard_case.") + testMethod + "()";
        try {
            interpreter.runString(run.c_str());
        }
        catch (const Base::Exception& error) {
            FAIL() << error.what();
        }
        EXPECT_GT(observed.load(), 0U);
        EXPECT_EQ(refused.load(), observed.load());
    }

    std::string _docName;
    App::Document* _document {nullptr};
    Gui::Document* _guiDocument {nullptr};
    App::DocumentObject* _object {nullptr};
    Gui::ViewProviderDocumentObject* _provider {nullptr};
};

TEST_F(PropertyMutationFrameStateGuiTest, DirectCloseIngressRespectsActiveMutationFrame)
{
    {
        App::Document::PropertyMutationFrameGuard guard(*_document);
        EXPECT_FALSE(Gui::submitDocumentClose(*_document, true));

        bool accepted = true;
        std::thread worker([&] { accepted = Gui::submitDocumentClose(*_document, true); });
        worker.join();
        EXPECT_FALSE(accepted);
        EXPECT_EQ(App::GetApplication().getDocument(_docName.c_str()), _document);
    }

    EXPECT_TRUE(App::GetApplication().closeDocument(_docName.c_str()));
    EXPECT_EQ(App::GetApplication().getDocument(_docName.c_str()), nullptr);
    _document = nullptr;
}

TEST_F(PropertyMutationFrameStateGuiTest, MeshPartTrimRefusesAtomicTargetDuringEdit)
{
    expectWorkbenchEditAdmissionRefused("MeshPartGui", "MeshPartTestsGui", "TrimByPlaneTest",
                                       "test_trim_below", "Mesh", "Mesh");
}

TEST_F(PropertyMutationFrameStateGuiTest, PointsMergeRefusesAtomicTargetDuringEdit)
{
    // The native GUI runner does not initialize Python workbenches. Import the
    // actual command module and establish the same test document directly.
    expectWorkbenchEditAdmissionRefused("PointsGui", "PointsTestsGui", "PointsCommandTests",
                                       "test_merge_point_clouds", "Points", "Merged",
                                       "import PointsGui\n_edit_guard_case.doc = App.newDocument('PointsCommandTest')");
}

TEST_F(PropertyMutationFrameStateGuiTest, ReverseEngineeringRefusesAtomicTargetDuringEdit)
{
    expectWorkbenchEditAdmissionRefused("ReverseEngineeringGui", "ReverseEngineeringTestsGui",
                                       "TaskSegmentationTest", "test_unused_mesh_from_automatic_segmentation",
                                       "Mesh", "Unused");
}

TEST_F(PropertyMutationFrameStateGuiTest, DetachedViewProviderGuardDocumentIsNull)
{
    EXPECT_EQ(_provider->propertyMutationGuardDocument(), _document);

    EXPECT_EQ(App::documentFromPropertyContainer(_provider), nullptr);
    {
        Gui::ViewProviderDocumentObject detached;
        EXPECT_EQ(detached.getObject(), nullptr);
        EXPECT_EQ(detached.propertyMutationGuardDocument(), nullptr);
        EXPECT_EQ(App::documentFromPropertyContainer(&detached), nullptr);
    }
    // Destroying another provider must not unregister the live one's resolver.
    EXPECT_EQ(_provider->propertyMutationGuardDocument(), _document);
}

TEST_F(PropertyMutationFrameStateGuiTest, ViewProviderAppendSignalIsGuarded)
{
    bool sawSignal = false;
    bool frameActive = false;
    bool closeAccepted = true;
    auto connection = App::GetApplication().signalAppendDynamicProperty.connect(
        [&](const App::Property& property) {
            if (property.getName() != std::string("ProviderDynamic")) {
                return;
            }
            sawSignal = true;
            frameActive = _document->propertyMutationFrameActive();
            closeAccepted = Gui::submitDocumentClose(*_document, true);
        }
    );
    auto* property = _provider->addDynamicProperty("App::PropertyInteger", "ProviderDynamic");
    connection.disconnect();

    ASSERT_NE(property, nullptr);
    EXPECT_TRUE(sawSignal);
    EXPECT_TRUE(frameActive);
    EXPECT_FALSE(closeAccepted);
    EXPECT_EQ(App::GetApplication().getDocument(_docName.c_str()), _document);
}

TEST_F(PropertyMutationFrameStateGuiTest, ViewProviderRenameSignalIsGuarded)
{
    auto* property = _provider->addDynamicProperty("App::PropertyInteger", "OldProviderName");
    ASSERT_NE(property, nullptr);

    bool sawSignal = false;
    bool frameActive = false;
    bool closeAccepted = true;
    auto connection = App::GetApplication().signalRenameDynamicProperty.connect(
        [&](const App::Property& renamed, const char*) {
            if (&renamed != property) {
                return;
            }
            sawSignal = true;
            frameActive = _document->propertyMutationFrameActive();
            closeAccepted = Gui::submitDocumentClose(*_document, true);
        }
    );
    EXPECT_TRUE(_provider->renameDynamicProperty(property, "NewProviderName"));
    connection.disconnect();

    EXPECT_TRUE(sawSignal);
    EXPECT_TRUE(frameActive);
    EXPECT_FALSE(closeAccepted);
    EXPECT_STREQ(_provider->getPropertyName(property), "NewProviderName");
    EXPECT_EQ(App::GetApplication().getDocument(_docName.c_str()), _document);
}

TEST_F(PropertyMutationFrameStateGuiTest, ViewProviderRemoveSignalIsGuarded)
{
    auto* property = _provider->addDynamicProperty("App::PropertyInteger", "RemoveMe");
    ASSERT_NE(property, nullptr);

    bool sawSignal = false;
    bool frameActive = false;
    bool closeAccepted = true;
    auto connection = App::GetApplication().signalRemoveDynamicProperty.connect(
        [&](const App::Property& removed) {
            if (&removed != property) {
                return;
            }
            sawSignal = true;
            frameActive = _document->propertyMutationFrameActive();
            closeAccepted = Gui::submitDocumentClose(*_document, true);
        }
    );
    EXPECT_TRUE(_provider->removeDynamicProperty("RemoveMe"));
    connection.disconnect();

    EXPECT_TRUE(sawSignal);
    EXPECT_TRUE(frameActive);
    EXPECT_FALSE(closeAccepted);
    EXPECT_EQ(_provider->getDynamicPropertyByName("RemoveMe"), nullptr);
    EXPECT_EQ(App::GetApplication().getDocument(_docName.c_str()), _document);
}

}  // namespace

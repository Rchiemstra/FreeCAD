// SPDX-License-Identifier: LGPL-2.1-or-later

#include <gtest/gtest.h>

#include <QApplication>

#include <src/App/InitApplication.h>

#include <App/Application.h>
#include <App/Document.h>
#include <App/DocumentObject.h>
#include <App/FeatureTest.h>
#include <App/MutationClassification.h>
#include <Base/Interpreter.h>
#include <Gui/Application.h>
#include <Gui/Document.h>
#include <Gui/DocumentExecutionIngress.h>
#include <Gui/ViewProviderDocumentObject.h>

#include <string>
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

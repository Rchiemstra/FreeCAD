// SPDX-License-Identifier: LGPL-2.1-or-later

#include <gtest/gtest.h>
#include <QApplication>
#include <QCoreApplication>
#include <QEventLoop>
#include <QScopeGuard>
#include <QTemporaryDir>

#include <App/Application.h>
#include <App/Document.h>
#include <App/DocumentObject.h>
#include <App/Link.h>
#include <App/Origin.h>
#include <App/Part.h>
#include <App/PropertyLinks.h>
#include <Gui/ActiveObjectList.h>
#include <Gui/Application.h>
#include <Gui/Document.h>
#include <Gui/MainWindow.h>
#include <Gui/ViewProviderCoordinateSystem.h>
#include <src/App/InitApplication.h>
#include <src/TimeScale.h>

#include <chrono>
#include <thread>

namespace
{
class DocumentProviderIncarnationTest: public ::testing::Test
{
protected:
    static void SetUpTestSuite()
    {
        if (qgetenv("QT_QPA_PLATFORM").isEmpty()) {
            qputenv("QT_QPA_PLATFORM", "offscreen");
        }
        if (!QApplication::instance()) {
            static int argc = 1;
            static char name[] = "DocumentProviderIncarnation";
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
        App::DocumentInitFlags flags;
        flags.createView = false;
        document = App::GetApplication().newDocument("ProviderIncarnation", "testUser", flags);
        ASSERT_NE(document, nullptr);
        guiDocument = Gui::Application::Instance->getDocument(document);
        ASSERT_NE(guiDocument, nullptr);
        document->setMaxUndoStackSize(8);
    }

    void TearDown() override
    {
        if (document) {
            App::GetApplication().closeDocument(document->getName());
        }
    }

    App::Document* document = nullptr;
    Gui::Document* guiDocument = nullptr;
};

TEST_F(DocumentProviderIncarnationTest, LookupTracksRegistrationRemovalAndUndoRestore)
{
    ASSERT_NE(guiDocument, nullptr);
    auto* object = document->addObject("App::FeatureTest", "Target");
    auto* other = document->addObject("App::FeatureTest", "Other");
    ASSERT_NE(object, nullptr);
    ASSERT_NE(other, nullptr);
    const auto incarnation = object->getIncarnation();
    const auto otherIncarnation = other->getIncarnation();
    auto* provider = guiDocument->getViewProvider(object);
    ASSERT_NE(provider, nullptr);
    EXPECT_EQ(guiDocument->getViewProvider(object, incarnation), provider);
    EXPECT_EQ(guiDocument->getViewProvider(object, otherIncarnation), nullptr);
    EXPECT_EQ(guiDocument->getViewProvider(object, App::DocumentObject::Incarnation {}), nullptr);

    document->openTransaction("Remove target");
    document->removeObject("Target");
    document->commitTransaction();
    EXPECT_EQ(document->getObject("Target"), nullptr);
    // The transaction retains the object and provider until undo or discard.
    EXPECT_EQ(guiDocument->getViewProvider(object, incarnation), nullptr);
    EXPECT_NE(guiDocument->getViewProvider(other, otherIncarnation), nullptr);

    guiDocument->undo(1);
    const auto deadline = std::chrono::steady_clock::now()
        + tests::scaledTimeout(std::chrono::seconds(30));
    while (std::chrono::steady_clock::now() < deadline) {
        QCoreApplication::sendPostedEvents(nullptr, 0);
        QCoreApplication::processEvents(QEventLoop::AllEvents);
        if (!guiDocument->isPerformingTransaction()
            && guiDocument->getViewProvider(object, incarnation) == provider) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    ASSERT_EQ(document->getObject("Target"), object);
    ASSERT_FALSE(guiDocument->isPerformingTransaction());
    EXPECT_EQ(guiDocument->getViewProvider(object), provider);
    EXPECT_EQ(guiDocument->getViewProvider(object, incarnation), provider);
    EXPECT_EQ(guiDocument->getViewProvider(object, otherIncarnation), nullptr);
}

TEST_F(DocumentProviderIncarnationTest, OriginWithAnExternalLinkCannotBeDeleted)
{
    QTemporaryDir directory;
    ASSERT_TRUE(directory.isValid());
    auto& application = App::GetApplication();
    const auto foreignName = application.getUniqueDocumentName("ExternalOriginOwner");
    App::DocumentInitFlags flags;
    flags.createView = false;
    auto* foreign = application.newDocument(foreignName.c_str(), "testUser", flags);
    ASSERT_NE(foreign, nullptr);
    const auto closeForeign = qScopeGuard([&] { application.closeDocument(foreignName.c_str()); });
    document->FileName.setValue(directory.filePath(QStringLiteral("origin.FCStd")).toStdString());
    foreign->FileName.setValue(directory.filePath(QStringLiteral("owner.FCStd")).toStdString());

    auto* origin = document->addObject<App::Origin>("StandaloneOrigin");
    auto* owner = foreign->addObject("App::FeatureTest", "Owner");
    ASSERT_NE(origin, nullptr);
    ASSERT_NE(owner, nullptr);
    auto* provider = guiDocument->getViewProvider(origin);
    ASSERT_NE(dynamic_cast<Gui::ViewProviderCoordinateSystem*>(provider), nullptr);
    ASSERT_FALSE(origin->hasInList());

    auto* link = dynamic_cast<App::PropertyXLink*>(
        owner->addDynamicProperty("App::PropertyXLink", "ExternalOrigin"));
    ASSERT_NE(link, nullptr);
    link->setValue(origin);

    EXPECT_TRUE(origin->hasInList());
    EXPECT_FALSE(provider->onDelete({}));
    EXPECT_EQ(link->getValue(), origin);
    EXPECT_EQ(document->getObject("StandaloneOrigin"), origin);
}

TEST_F(DocumentProviderIncarnationTest, ActiveObjectResolvesThroughALocalLinkToAForeignPart)
{
    QTemporaryDir directory;
    ASSERT_TRUE(directory.isValid());
    auto& application = App::GetApplication();
    const auto foreignName = application.getUniqueDocumentName("ActiveExternalPart");
    App::DocumentInitFlags flags;
    flags.createView = false;
    auto* foreign = application.newDocument(foreignName.c_str(), "testUser", flags);
    ASSERT_NE(foreign, nullptr);
    const auto closeForeign = qScopeGuard([&] { application.closeDocument(foreignName.c_str()); });
    document->FileName.setValue(directory.filePath(QStringLiteral("active.FCStd")).toStdString());
    foreign->FileName.setValue(directory.filePath(QStringLiteral("source.FCStd")).toStdString());

    auto* part = foreign->addObject<App::Part>("SourcePart");
    auto* child = foreign->addObject("App::FeatureTest", "Child");
    auto* link = document->addObject<App::Link>("LocalLink");
    ASSERT_NE(part, nullptr);
    ASSERT_NE(child, nullptr);
    ASSERT_NE(link, nullptr);
    part->addObject(child);
    link->setLink(-1, part);

    Gui::ActiveObjectList activeObjects(guiDocument);
    activeObjects.setObject(child, "test-child");
    App::DocumentObject* parent = nullptr;
    std::string subname;
    EXPECT_EQ(activeObjects.getObject<App::DocumentObject*>("test-child", &parent, &subname), child);
    EXPECT_EQ(parent, link);
    EXPECT_EQ(subname, "Child.");

    auto* nestedPart = foreign->addObject<App::Part>("NestedPart");
    auto* nestedChild = foreign->addObject("App::FeatureTest", "NestedChild");
    ASSERT_NE(nestedPart, nullptr);
    ASSERT_NE(nestedChild, nullptr);
    part->addObject(nestedPart);
    nestedPart->addObject(nestedChild);
    activeObjects.setObject(nestedChild, "nested-child");
    parent = nullptr;
    subname.clear();
    EXPECT_EQ(activeObjects.getObject<App::DocumentObject*>("nested-child", &parent, &subname),
              nestedChild);
    EXPECT_EQ(parent, link);
    EXPECT_EQ(subname, "NestedPart.NestedChild.");
    activeObjects.setObject(nullptr, "nested-child");
    activeObjects.setObject(nullptr, "test-child");
    EXPECT_FALSE(activeObjects.hasObject("test-child"));
}
}

// SPDX-License-Identifier: LGPL-2.1-or-later
#include <gtest/gtest.h>

#include <QApplication>

#include <App/Application.h>
#include <App/Document.h>
#include <App/DocumentObjectGroup.h>
#include <Gui/Application.h>
#include <Gui/Document.h>
#include <Gui/MainWindow.h>
#include <Gui/Tree.h>
#include <src/App/InitApplication.h>

#include <memory>
#include <string>

namespace
{
class TreeWidgetDestructionTest: public ::testing::Test
{
protected:
    static void SetUpTestSuite()
    {
        qputenv("QT_QPA_PLATFORM", "offscreen");
        if (!QApplication::instance()) {
            static int argc = 1;
            static char name[] = "TreeWidgetDestruction";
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
        tree = std::make_unique<Gui::TreeWidget>("TreeWidgetDestruction");
        App::DocumentInitFlags flags;
        flags.createView = false;
        name = App::GetApplication().getUniqueDocumentName("TreeWidgetDestruction");
        doc = App::GetApplication().newDocument(name.c_str(), "testUser", flags);
        ASSERT_NE(doc, nullptr);
        auto* group = doc->addObject<App::DocumentObjectGroup>("Group");
        ASSERT_NE(group, nullptr);
        auto* child = doc->addObject("App::FeatureTest", "Child");
        ASSERT_NE(child, nullptr);
        group->addObject(child);
        Gui::TreeWidget::updateStatus(false);
        QApplication::processEvents();
        tree->expandAll();
        QApplication::processEvents();
    }

    void TearDown() override
    {
        tree.reset();
        if (doc && App::GetApplication().getDocument(name.c_str())) {
            App::GetApplication().closeDocument(name.c_str());
            QApplication::processEvents();
        }
        doc = nullptr;
    }

    App::Document* doc = nullptr;
    std::string name;
    std::unique_ptr<Gui::TreeWidget> tree;
};

TEST_F(TreeWidgetDestructionTest, destroysTreeWithOpenDocumentAndObjects)
{
    auto* guiDoc = Gui::Application::Instance->getDocument(doc);
    ASSERT_NE(guiDoc, nullptr);
    auto* docItem = tree->getDocumentItem(guiDoc);
    ASSERT_NE(docItem, nullptr);
    ASSERT_GT(docItem->childCount(), 0);

    tree.reset();

    EXPECT_NE(doc->getObject("Group"), nullptr);
    EXPECT_NE(doc->getObject("Child"), nullptr);
    EXPECT_EQ(doc->getObject("Child")->getDocument(), doc);
}
}  // namespace

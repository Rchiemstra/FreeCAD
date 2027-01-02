// SPDX-License-Identifier: LGPL-2.1-or-later

#include <gtest/gtest.h>

#include <QListWidget>

#include <App/Application.h>
#include <App/Document.h>
#include <Base/Interpreter.h>
#include <Gui/Application.h>
#include <Gui/Control.h>
#include <Gui/DockWindowManager.h>
#include <Gui/Document.h>
#include <Gui/Selection/Selection.h>
#include <Gui/TaskElementColors.h>
#include <Gui/ViewProvider.h>

#include "CollaborationGuiTestHelpers.h"
#include "QtApplicationEnvironment.h"

namespace
{
class TaskElementColorsTest: public ::testing::Test
{
protected:
    static void SetUpTestSuite()
    {
        Gui::Test::ensureGuiApplication();
        if (!Gui::Control().taskPanel()) {
            auto* dockManager = Gui::DockWindowManager::instance();
            auto* tasks = dockManager->findRegisteredDockWindow("Std_TaskView");
            ASSERT_NE(tasks, nullptr);
            ASSERT_NE(dockManager->addDockWindow("Tasks", tasks, Qt::RightDockWidgetArea), nullptr);
        }
        Base::Interpreter().runString("import Part, PartGui");
    }

    void SetUp() override
    {
        doc = App::GetApplication().newDocument("ElementColors");
        ASSERT_NE(doc, nullptr);
        auto* guiDoc = Gui::Application::Instance->getDocument(doc);
        ASSERT_NE(guiDoc, nullptr);
        Gui::Application::Instance->setActiveDocument(guiDoc);
        App::GetApplication().setActiveDocument(doc->getName());
        Base::Interpreter().runString(
            "doc = App.ActiveDocument\n"
            "box = doc.addObject('Part::Box', 'Box')\n"
            "group = doc.addObject('App::DocumentObjectGroup', 'Group')\n"
            "link = doc.addObject('App::Link', 'Link')\n"
            "link.LinkedObject = box\n"
            "group.addObject(link)\n"
        );
        Gui::Test::recomputeWithoutBlockingGui(*doc);
        auto* parent = guiDoc->getViewProvider(doc->getObject("Group"));
        auto* link = guiDoc->getViewProvider(doc->getObject("Link"));
        ASSERT_NE(parent, nullptr);
        ASSERT_NE(link, nullptr);
        link->setElementColors({{"Face1", Base::Color(1.0F, 0.0F, 0.0F)}});
        ASSERT_TRUE(guiDoc->setEdit(parent, Gui::ViewProvider::Color, "Link."));
        ASSERT_EQ(guiDoc->getInEdit(), link);

        auto* dialog = dynamic_cast<Gui::TaskElementColors*>(Gui::Control().activeDialog(doc));
        ASSERT_NE(dialog, nullptr);
        ASSERT_EQ(dialog->getDialogContent().size(), 1U);
        auto* list = dialog->getDialogContent().front()->findChild<QListWidget*>("elementList");
        ASSERT_NE(list, nullptr);
        const auto rows = list->findItems("Face1", Qt::MatchExactly);
        ASSERT_EQ(rows.size(), 1);
        face = rows.front();
    }

    void TearDown() override
    {
        if (doc) {
            if (auto* dialog = Gui::Control().activeDialog(doc)) {
                dialog->reject();
            }
            Gui::Selection().clearSelection();
            App::GetApplication().closeDocument(doc->getName());
        }
    }

    App::Document* doc = nullptr;
    QListWidgetItem* face = nullptr;
};

TEST_F(TaskElementColorsTest, SelectsFaceThroughParent)
{
    ASSERT_FALSE(face->isSelected());
    ASSERT_TRUE(Gui::Selection().addSelection(doc->getName(), "Group", "Link.Face1"));
    EXPECT_TRUE(face->isSelected());
}

TEST_F(TaskElementColorsTest, DeselectsFaceThroughParent)
{
    face->setSelected(true);
    ASSERT_TRUE(Gui::Selection().isSelected(doc->getName(), "Group", "Link.Face1"));
    Gui::Selection().rmvSelection(doc->getName(), "Group", "Link.Face1");
    EXPECT_FALSE(face->isSelected());
}
}  // namespace

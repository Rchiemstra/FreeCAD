// SPDX-License-Identifier: LGPL-2.1-or-later

#include <gtest/gtest.h>
#include <QApplication>
#include <QLineEdit>
#include <string>

#include <App/Application.h>
#include <App/Document.h>
#include <App/DocumentObject.h>
#include <Base/Interpreter.h>
#include <Gui/Application.h>
#include <Gui/Command.h>
#include <Gui/Control.h>
#include <Gui/DockWindowManager.h>
#include <Gui/Document.h>
#include <Gui/MainWindow.h>
#include <Gui/Selection/Selection.h>
#include <Gui/TaskView/TaskDialog.h>
#include <Mod/Measure/App/MeasureBase.h>
#include "QtApplicationEnvironment.h"

namespace
{
class MeasureDocument
{
public:
    MeasureDocument()
        : name(App::GetApplication().getUniqueDocumentName("MeasureSelection"))
        , doc(App::GetApplication().newDocument(name.c_str(), "MeasureSelection"))
    {}
    ~MeasureDocument()
    {
        if (Gui::Control().activeDialog()) {
            Gui::Control().closeDialog();
        }
        Gui::Selection().clearSelection();
        App::GetApplication().closeDocument(name.c_str());
    }
    std::string name;
    App::Document* doc;
};

TEST(TaskMeasureSelection, UnsupportedSelectionPreservesSelectionAndClearsPreview)
{
    Gui::Test::ensureGuiApplication();
    if (!Gui::Control().taskPanel()) {
        auto* dockManager = Gui::DockWindowManager::instance();
        auto* tasks = dockManager->findRegisteredDockWindow("Std_TaskView");
        ASSERT_NE(tasks, nullptr);
        ASSERT_NE(dockManager->addDockWindow("Tasks", tasks, Qt::RightDockWidgetArea), nullptr);
    }
    Base::Interpreter().runString("import Part, PartGui, MeasureGui");
    MeasureDocument document;
    auto* box = document.doc->addObject("Part::Box", "Box");
    auto* part = document.doc->addObject("App::Part", "Container");
    ASSERT_NE(box, nullptr);
    ASSERT_NE(part, nullptr);
    part->Label.setValue("Selected container");
    document.doc->recompute();
    auto* guiDocument = Gui::Application::Instance->getDocument(document.doc);
    ASSERT_NE(guiDocument, nullptr);
    auto* view = guiDocument->getActiveView();
    ASSERT_NE(view, nullptr);
    Gui::Application::Instance->setActiveDocument(guiDocument);
    Gui::getMainWindow()->setActiveWindow(view);
    ASSERT_EQ(Gui::getMainWindow()->activeWindow(), view);
    Gui::Selection().clearSelection();

    auto& commands = Gui::Application::Instance->commandManager();
    auto* measureCommand = commands.getCommandByName("Std_Measure");
    ASSERT_NE(measureCommand, nullptr);
    ASSERT_TRUE(measureCommand->isActive());
    commands.runCommandByName("Std_Measure");
    QApplication::processEvents();  // Deliver TaskMeasure's queued invoke exactly once.
    auto* dialog = Gui::Control().activeDialog();
    ASSERT_NE(dialog, nullptr);
    QList<QLineEdit*> edits;
    for (auto* content : dialog->getDialogContent()) {
        edits.append(content->findChildren<QLineEdit*>());
    }
    ASSERT_EQ(edits.size(), 1);
    auto* result = edits.front();

    ASSERT_TRUE(Gui::Selection().addSelection(document.name.c_str(), box->getNameInDocument()));
    ASSERT_EQ(document.doc->countObjectsOfType<Measure::MeasureBase>(), 1);
    ASSERT_NE(result->text(), QStringLiteral("-"));

    EXPECT_TRUE(Gui::Selection().addSelection(document.name.c_str(), part->getNameInDocument()));
    const auto selection = Gui::Selection().getSelection();
    EXPECT_EQ(selection.size(), 2);
    App::DocumentObject* selectedPart = nullptr;
    for (const auto& item : selection) {
        if (item.pObject == part) {
            selectedPart = item.pObject;
        }
    }
    EXPECT_NE(selectedPart, nullptr);
    if (selectedPart) {
        EXPECT_STREQ(selectedPart->Label.getValue(), "Selected container");
    }
    EXPECT_EQ(result->text(), QStringLiteral("-"));
    EXPECT_EQ(document.doc->countObjectsOfType<Measure::MeasureBase>(), 0);
}
}  // namespace

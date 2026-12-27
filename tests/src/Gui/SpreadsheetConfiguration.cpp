// SPDX-License-Identifier: LGPL-2.1-or-later

#include <gtest/gtest.h>

#include <string>
#include <utility>
#include <vector>

#include <QApplication>
#include <QDialog>
#include <QEvent>
#include <QGraphicsProxyWidget>
#include <QGraphicsScene>
#include <QGraphicsView>
#include <QItemSelectionModel>
#include <QLineEdit>
#include <QMessageBox>
#include <QTimer>

#include <App/Application.h>
#include <App/Document.h>
#include <App/Expression.h>
#include <App/ExpressionParser.h>
#include <App/ObjectIdentifier.h>
#include <App/PropertyStandard.h>
#include <App/Range.h>
#include <Base/Interpreter.h>
#include <Gui/Application.h>
#include <Mod/Spreadsheet/App/Cell.h>
#include <Mod/Spreadsheet/App/Sheet.h>
#include <Mod/Spreadsheet/Gui/SpreadsheetView.h>
#include <Mod/Spreadsheet/Gui/ViewProviderSpreadsheet.h>

#include "QtApplicationEnvironment.h"

namespace
{
class CloseUnexpectedMessage: public QObject
{
public:
    bool shown = false;

    bool eventFilter(QObject* object, QEvent* event) override
    {
        if (event->type() == QEvent::Show) {
            if (auto* message = qobject_cast<QMessageBox*>(object)) {
                shown = true;
                QTimer::singleShot(0, message, &QDialog::reject);
            }
        }
        return false;
    }
};
}  // namespace

TEST(SpreadsheetConfiguration, UsesEditedRange)
{
    Gui::Test::ensureGuiApplication();
    Base::Interpreter().runString("import Spreadsheet, SpreadsheetGui");
    auto& app = App::GetApplication();
    const auto name = app.getUniqueDocumentName("SpreadsheetConfiguration");
    auto* doc = app.newDocument(name.c_str());
    ASSERT_NE(doc, nullptr);
    struct CloseDocument
    {
        std::string name;
        ~CloseDocument()
        {
            App::GetApplication().closeDocument(name.c_str());
        }
    } close {name};

    auto* sheet = doc->addObject<Spreadsheet::Sheet>("Sheet");
    ASSERT_NE(sheet, nullptr);
    const std::pair<const char*, const char*> cells[] = {
        {"A1", "OriginalAnchor"},
        {"F1", "EditedAnchor"},
        {"A2", "OriginalOne"},
        {"A3", "OriginalTwo"},
        {"F2", "EditedOne"},
        {"F3", "EditedTwo"},
        {"B2", "11"},
        {"C2", "12"},
        {"B3", "21"},
        {"C3", "22"},
        {"G2", "31"},
        {"H2", "32"},
        {"G3", "41"},
        {"H3", "42"},
    };
    for (const auto& cell : cells) {
        sheet->setCell(cell.first, cell.second);
    }
    doc->recompute();

    auto* provider = Gui::Application::Instance->getViewProvider<SpreadsheetGui::ViewProviderSheet>(
        sheet
    );
    ASSERT_NE(provider, nullptr);
    provider->showSheetMdi();
    auto* view = qobject_cast<SpreadsheetGui::SheetView*>(Gui::Application::Instance->activeView());
    ASSERT_NE(view, nullptr);
    view->select(App::CellAddress("A1"), App::CellAddress("C1"), QItemSelectionModel::ClearAndSelect);
    QObject* table = nullptr;
    for (auto* graphicsView : view->findChildren<QGraphicsView*>()) {
        if (!graphicsView->scene()) {
            continue;
        }
        for (auto* item : graphicsView->scene()->items()) {
            auto* proxy = qgraphicsitem_cast<QGraphicsProxyWidget*>(item);
            auto* widget = proxy ? proxy->widget() : nullptr;
            if (widget && widget->metaObject()->indexOfSlot("onConfSetup()") >= 0) {
                ASSERT_EQ(table, nullptr);
                table = widget;
            }
        }
    }
    ASSERT_NE(table, nullptr);

    bool visited = false;
    bool controlsFound = false;
    bool initialRangeCorrect = false;
    CloseUnexpectedMessage closer;
    qApp->installEventFilter(&closer);
    QTimer timer;
    timer.setSingleShot(true);
    QObject::connect(&timer, &QTimer::timeout, [&] {
        auto* dialog = qobject_cast<QDialog*>(QApplication::activeModalWidget());
        if (!dialog) {
            return;
        }
        visited = dialog->objectName() == QStringLiteral("DlgSheetConf");
        auto* start = dialog->findChild<QLineEdit*>(QStringLiteral("lineEditStart"));
        auto* end = dialog->findChild<QLineEdit*>(QStringLiteral("lineEditEnd"));
        auto* prop = dialog->findChild<QLineEdit*>(QStringLiteral("lineEditProp"));
        controlsFound = start && end && prop;
        if (!visited || !controlsFound) {
            dialog->reject();
            return;
        }
        initialRangeCorrect = start->text() == QStringLiteral("A1")
            && end->text() == QStringLiteral("C1");
        start->setText(QStringLiteral("F1"));
        end->setText(QStringLiteral("H1"));
        prop->setText(QStringLiteral(".EditedMode"));
        dialog->accept();
        if (dialog->isVisible()) {
            dialog->reject();
        }
    });
    timer.start(0);
    const bool invoked = QMetaObject::invokeMethod(table, "onConfSetup", Qt::DirectConnection);
    timer.stop();
    qApp->removeEventFilter(&closer);
    EXPECT_TRUE(invoked);
    EXPECT_TRUE(visited);
    EXPECT_TRUE(controlsFound);
    EXPECT_TRUE(initialRangeCorrect);
    EXPECT_FALSE(closer.shown);

    auto* original = sheet->getCell(App::CellAddress("A1"));
    auto* edited = sheet->getCell(App::CellAddress("F1"));
    ASSERT_NE(original, nullptr);
    ASSERT_NE(edited, nullptr);
    const auto* originalText = freecad_cast<const App::StringExpression*>(original->getExpression());
    ASSERT_NE(originalText, nullptr);
    EXPECT_EQ(originalText->getText(), "OriginalAnchor");
    std::string editedContent;
    ASSERT_TRUE(edited->getStringContent(editedContent));
    EXPECT_NE(editedContent.find("EditedMode"), std::string::npos);

    auto* mode = freecad_cast<App::PropertyEnumeration*>(sheet->getPropertyByName("EditedMode"));
    ASSERT_NE(mode, nullptr);
    EXPECT_EQ(mode->getEnumVector(), (std::vector<std::string> {"EditedOne", "EditedTwo"}));
    bool foundBinding = false;
    for (const auto& entry : sheet->ExpressionEngine.getExpressions()) {
        const auto path = entry.first.toString();
        if (path.find("Bind") != std::string::npos && path.find("G1") != std::string::npos
            && path.find("H1") != std::string::npos) {
            foundBinding = true;
        }
    }
    EXPECT_TRUE(foundBinding);
    auto expectValue = [&](const char* address, double expected) {
        auto* property = sheet->getPropertyByName(address);
        if (auto* number = freecad_cast<App::PropertyFloat*>(property)) {
            EXPECT_DOUBLE_EQ(number->getValue(), expected);
        }
        else if (auto* integer = freecad_cast<App::PropertyInteger*>(property)) {
            EXPECT_EQ(integer->getValue(), static_cast<long>(expected));
        }
        else {
            ADD_FAILURE() << "Missing numeric cell " << address;
        }
    };
    expectValue("G1", 31);
    expectValue("H1", 32);
    mode->setValue(1L);
    doc->recompute();
    expectValue("G1", 41);
    expectValue("H1", 42);
}

// SPDX-License-Identifier: LGPL-2.1-or-later

#include <gtest/gtest.h>

#include <QApplication>
#include <QMenu>
#include <QMenuBar>
#include <QTest>

#include <Gui/Action.h>
#include <Gui/Application.h>
#include <Gui/Command.h>
#include <Gui/MainWindow.h>
#include <Gui/MenuManager.h>

#include "QtApplicationEnvironment.h"

namespace
{
constexpr auto childMarker = "FREECAD_MENU_SHORTCUTS_TEST_CHILD";

class CountingCommand: public Gui::Command
{
public:
    CountingCommand(const char* name, const char* shortcut, int& count)
        : Command(name)
        , count(count)
    {
        sMenuText = name;
        sAccel = shortcut;
        eType = 0;
    }
    const char* className() const override
    {
        return "CountingCommand";
    }

private:
    void activated(int) override
    {
        ++count;
    }
    int& count;
};

void setupMenu(const char* command)
{
    Gui::MenuItem root;
    auto* menu = new Gui::MenuItem;
    menu->setCommand("MenuShortcutsTestMenu");
    auto* submenu = new Gui::MenuItem;
    submenu->setCommand("MenuShortcutsTestSubmenu");
    *submenu << std::string(command);
    menu->appendItem(submenu);
    *menu << std::string(command);
    root.appendItem(menu);
    Gui::MenuManager::getInstance()->setup(&root);
}

TEST(MenuShortcuts, hiddenMenuBarKeepsOnlyCurrentMenuShortcuts)
{
    Gui::Test::ensureGuiApplication(qEnvironmentVariableIsSet(childMarker));
    if (!qEnvironmentVariableIsSet(childMarker)) {
        Gui::Test::expectIsolatedGuiTest(
            QStringLiteral("MenuShortcuts.hiddenMenuBarKeepsOnlyCurrentMenuShortcuts"),
            QString::fromLatin1(childMarker)
        );
        return;
    }

    int firstCount = 0;
    int secondCount = 0;
    int contextCount = 0;
    auto& commands = Gui::Application::Instance->commandManager();
    auto* first = new CountingCommand("MenuShortcuts_First", "Ctrl+Alt+F9", firstCount);
    auto* second = new CountingCommand("MenuShortcuts_Second", "Ctrl+Alt+F10", secondCount);
    auto* context = new CountingCommand("MenuShortcuts_Context", "Ctrl+Alt+F11", contextCount);
    commands.addCommand(first);
    commands.addCommand(second);
    commands.addCommand(context);

    auto* window = Gui::getMainWindow();
    setupMenu("MenuShortcuts_First");
    window->show();
    window->menuBar()->hide();
    window->activateWindow();
    window->setFocus();
    QApplication::processEvents();
    ASSERT_NE(first->getAction(), nullptr);
    EXPECT_TRUE(window->actions().contains(first->getAction()->action()));
    Gui::MenuManager::getInstance()->setup(nullptr);
    EXPECT_TRUE(window->actions().contains(first->getAction()->action()));

    QTest::keyClick(window, Qt::Key_F9, Qt::ControlModifier | Qt::AltModifier);
    EXPECT_EQ(firstCount, 1);

    setupMenu("MenuShortcuts_Second");
    QApplication::processEvents();
    ASSERT_NE(second->getAction(), nullptr);
    EXPECT_FALSE(window->actions().contains(first->getAction()->action()));
    EXPECT_TRUE(window->actions().contains(second->getAction()->action()));
    QTest::keyClick(window, Qt::Key_F9, Qt::ControlModifier | Qt::AltModifier);
    EXPECT_EQ(firstCount, 1);
    QTest::keyClick(window, Qt::Key_F10, Qt::ControlModifier | Qt::AltModifier);
    EXPECT_EQ(secondCount, 1);

    Gui::MenuItem contextItems;
    contextItems << std::string("MenuShortcuts_Context");
    QMenu contextMenu;
    Gui::MenuManager::getInstance()->setupContextMenu(&contextItems, contextMenu);
    ASSERT_NE(context->getAction(), nullptr);
    EXPECT_FALSE(window->actions().contains(context->getAction()->action()));
    QTest::keyClick(window, Qt::Key_F11, Qt::ControlModifier | Qt::AltModifier);
    EXPECT_EQ(contextCount, 0);
}
}  // namespace

// SPDX-License-Identifier: LGPL-2.1-or-later

#include <gtest/gtest.h>

#include <QAction>
#include <QApplication>
#include <QDockWidget>
#include <QPointer>
#include <QString>
#include <QToolButton>
#include <QWidget>

#include <Gui/Action.h>
#include <Gui/Application.h>
#include <Gui/Command.h>
#include <Gui/DockWindowManager.h>
#include <Gui/MainWindow.h>

#include "QtApplicationEnvironment.h"

namespace
{

constexpr auto bottomPanelDockName = "BottomPanelsTestDock";
constexpr auto childMarker = "FREECAD_BOTTOM_PANELS_TEST_CHILD";

class BottomPanelsTest: public ::testing::Test
{
protected:
    void SetUp() override
    {
        Gui::Test::ensureGuiApplication(qEnvironmentVariableIsSet(childMarker));
        if (!qEnvironmentVariableIsSet(childMarker)) {
            return;
        }
        window = Gui::MainWindow::getInstance();
        ASSERT_NE(window, nullptr);
        originalWindowVisible = window->isVisible();
    }

    void TearDown() override
    {
        if (testDock) {
            auto* manager = Gui::DockWindowManager::instance();
            if (manager && manager->getDockContainer(bottomPanelDockName) == testDock) {
                QWidget* content = manager->removeDockWindow(bottomPanelDockName);
                delete content;
            }
            else {
                delete testDock;
            }
            testDock = nullptr;
        }
        if (!testWidget.isNull()) {
            delete testWidget;
            testWidget = nullptr;
        }
        if (window && window->isVisible() != originalWindowVisible) {
            window->setVisible(originalWindowVisible);
        }
    }

    Gui::MainWindow* window {nullptr};
    QPointer<QDockWidget> testDock;
    QPointer<QWidget> testWidget;
    bool originalWindowVisible {false};
};

TEST_F(BottomPanelsTest, toggleStateTracksBottomDockVisibilityAndArea)
{
    if (!qEnvironmentVariableIsSet(childMarker)) {
        Gui::Test::expectIsolatedGuiTest(
            QStringLiteral("BottomPanelsTest.toggleStateTracksBottomDockVisibilityAndArea"),
            QString::fromLatin1(childMarker)
        );
        return;
    }

    auto* toggleButton = window->findChild<QToolButton*>(QStringLiteral("toggleBottomPanelsButton"));
    ASSERT_NE(toggleButton, nullptr);
    ASSERT_TRUE(toggleButton->isCheckable());

    auto* command = Gui::Application::Instance->commandManager().getCommandByName(
        "Std_ToggleBottomPanels"
    );
    ASSERT_NE(command, nullptr);
    command->initAction();
    auto* action = command->getAction();
    ASSERT_NE(action, nullptr);
    auto* commandAction = action->action();
    ASSERT_NE(commandAction, nullptr);
    ASSERT_TRUE(commandAction->isCheckable());

    const auto expectChecked = [&](bool expected, const char* step) {
        SCOPED_TRACE(step);
        EXPECT_EQ(toggleButton->isChecked(), expected);
        EXPECT_EQ(action->isChecked(), expected);
    };

    expectChecked(false, "startup with no bottom dock shown");

    window->loadWindowSettings();
    expectChecked(false, "restored main window with no bottom dock");

    auto* content = new QWidget(window);
    content->setObjectName(QStringLiteral("BottomPanelsTestContent"));
    content->setWindowTitle(QStringLiteral("Bottom Panels Test"));
    testWidget = content;
    auto* dock = Gui::DockWindowManager::instance()
                     ->addDockWindow(bottomPanelDockName, content, Qt::BottomDockWidgetArea);
    testDock = dock;
    ASSERT_NE(dock, nullptr);
    ASSERT_EQ(window->dockWidgetArea(dock), Qt::BottomDockWidgetArea);
    EXPECT_FALSE(dock->isVisible());
    expectChecked(false, "added hidden bottom dock");

    dock->show();
    EXPECT_TRUE(dock->isVisible());
    expectChecked(true, "shown bottom dock");

    dock->close();
    EXPECT_FALSE(dock->isVisible());
    expectChecked(false, "closed bottom dock directly");

    dock->show();
    EXPECT_TRUE(dock->isVisible());
    expectChecked(true, "shown bottom dock after direct close");

    ASSERT_TRUE(dock->toggleViewAction()->isChecked());
    dock->toggleViewAction()->trigger();
    EXPECT_FALSE(dock->isVisible());
    expectChecked(false, "closed bottom dock via toggle action");

    ASSERT_FALSE(dock->toggleViewAction()->isChecked());
    dock->toggleViewAction()->trigger();
    EXPECT_TRUE(dock->isVisible());
    expectChecked(true, "shown bottom dock via toggle action");

    window->addDockWidget(Qt::LeftDockWidgetArea, dock);
    EXPECT_EQ(window->dockWidgetArea(dock), Qt::LeftDockWidgetArea);
    EXPECT_TRUE(dock->isVisible());
    expectChecked(false, "moved visible bottom dock to left area");

    window->addDockWidget(Qt::BottomDockWidgetArea, dock);
    EXPECT_EQ(window->dockWidgetArea(dock), Qt::BottomDockWidgetArea);
    EXPECT_TRUE(dock->isVisible());
    expectChecked(true, "moved visible dock back to bottom area");

    dock->hide();
    EXPECT_FALSE(dock->isVisible());
    expectChecked(false, "hidden bottom dock before moving areas");

    window->addDockWidget(Qt::RightDockWidgetArea, dock);
    EXPECT_EQ(window->dockWidgetArea(dock), Qt::RightDockWidgetArea);
    expectChecked(false, "moved hidden dock to right area");

    dock->show();
    EXPECT_TRUE(dock->isVisible());
    expectChecked(false, "shown dock in right area");

    window->addDockWidget(Qt::BottomDockWidgetArea, dock);
    EXPECT_EQ(window->dockWidgetArea(dock), Qt::BottomDockWidgetArea);
    EXPECT_TRUE(dock->isVisible());
    expectChecked(true, "moved visible right dock back to bottom area");

    commandAction->trigger();
    EXPECT_FALSE(dock->isVisible());
    expectChecked(false, "command action hid bottom dock");

    commandAction->trigger();
    EXPECT_TRUE(dock->isVisible());
    expectChecked(true, "command action restored bottom dock");

    toggleButton->click();
    EXPECT_FALSE(dock->isVisible());
    expectChecked(false, "toggle button hid bottom dock");

    toggleButton->click();
    EXPECT_TRUE(dock->isVisible());
    expectChecked(true, "toggle button restored bottom dock");

    command->testActive();
    expectChecked(true, "command refresh with visible bottom dock");
}

TEST_F(BottomPanelsTest, dockVisibilityNotificationDuringWindowDestruction)
{
    if (!qEnvironmentVariableIsSet(childMarker)) {
        const auto previousPlatform = qgetenv("QT_QPA_PLATFORM");
        const bool platformWasSet = qEnvironmentVariableIsSet("QT_QPA_PLATFORM");
        qputenv("QT_QPA_PLATFORM", "offscreen");
        Gui::Test::expectIsolatedGuiTest(
            QStringLiteral("BottomPanelsTest.dockVisibilityNotificationDuringWindowDestruction"),
            QString::fromLatin1(childMarker)
        );
        if (platformWasSet) {
            qputenv("QT_QPA_PLATFORM", previousPlatform);
        }
        else {
            qunsetenv("QT_QPA_PLATFORM");
        }
        return;
    }

    auto* content = new QWidget(window);
    testWidget = content;
    testDock = Gui::DockWindowManager::instance()
                   ->addDockWindow(bottomPanelDockName, content, Qt::BottomDockWidgetArea);
    ASSERT_FALSE(testDock.isNull());

    bool notified = false;
    QObject::connect(window, &QObject::destroyed, testDock.data(), [&] {
        EXPECT_EQ(Gui::MainWindow::getInstance(), nullptr);
        ASSERT_FALSE(testDock.isNull());
        notified = true;
        testDock->visibilityChanged(false);
        testDock->toggleViewAction()->triggered(false);
        testDock->topLevelChanged(false);
        testDock->dockLocationChanged(Qt::LeftDockWidgetArea);
    });

    auto* windowToDelete = window;
    window = nullptr;  // TearDown must not access the deleted window.
    delete windowToDelete;
    EXPECT_TRUE(notified);
    EXPECT_TRUE(testDock.isNull());
    EXPECT_TRUE(testWidget.isNull());
}

}  // namespace

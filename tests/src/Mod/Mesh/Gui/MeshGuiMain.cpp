// SPDX-License-Identifier: LGPL-2.1-or-later

#include <gtest/gtest.h>
#include <QApplication>

#include <Gui/Application.h>
#include <Gui/MainWindow.h>

int main(int argc, char** argv)
{
    ::testing::InitGoogleTest(&argc, argv);
    const int result = RUN_ALL_TESTS();
    // The fixture creates these objects when the first test needs them. This program
    // owns them, so it deletes them in the same order as FreeCAD does when it ends.
    delete Gui::MainWindow::getInstance();
    delete Gui::Application::Instance;
    delete QApplication::instance();
    return result;
}

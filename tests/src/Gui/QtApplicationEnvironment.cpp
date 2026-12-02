// SPDX-License-Identifier: LGPL-2.1-or-later

#include <gtest/gtest.h>

#include <QApplication>

namespace
{

// Whichever test runs first creates the QApplication, and all later ones share
// it. Delete it after the last test, as FreeCAD does when it exits: Qt frees its
// font, paint engine and OpenGL context caches only then.
class QtApplicationEnvironment: public ::testing::Environment
{
public:
    void TearDown() override
    {
        delete QCoreApplication::instance();
    }
};

::testing::Environment* const qtApplicationEnvironment
    = ::testing::AddGlobalTestEnvironment(new QtApplicationEnvironment);

}  // namespace

// SPDX-License-Identifier: LGPL-2.1-or-later

#include <gtest/gtest.h>
#include <QApplication>

int main(int argc, char** argv)
{
    ::testing::InitGoogleTest(&argc, argv);
    const int result = RUN_ALL_TESTS();
    // The fixtures lazily create the application, after selecting a platform.
    // This executable owns that instance and can release it after all tests.
    delete QApplication::instance();
    return result;
}

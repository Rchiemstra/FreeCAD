// SPDX-License-Identifier: LGPL-2.1-or-later

#include <gtest/gtest.h>
#include <memory>
#include <map>

#include <Mod/Spreadsheet/App/PropertyColumnWidths.h>
#include <Mod/Spreadsheet/App/PropertyRowHeights.h>
#include "src/App/InitApplication.h"

class SpreadsheetPropertyDimensionsTest: public ::testing::Test
{
protected:
    static void SetUpTestSuite() { tests::initApplication(); }
};

template<typename Property>
void checkSetCopyPaste()
{
    Property source;
    source.setValue(2, 42);
    EXPECT_EQ(source.getValue(2), 42);
    source.setValues(std::map<int, int> {{1, 23}, {3, 56}});
    EXPECT_EQ(source.getValue(1), 23);
    EXPECT_EQ(source.getValue(3), 56);
    std::unique_ptr<App::Property> copy(source.Copy());
    Property target;
    target.Paste(*copy);
    EXPECT_EQ(target.getValues(), source.getValues());
    target.setValue(1, -1);
    EXPECT_EQ(target.getValue(1), 23);
    target.setValue(1, 67);
    EXPECT_EQ(target.getValue(1), 67);
    EXPECT_EQ(source.getValue(1), 23);
}

TEST_F(SpreadsheetPropertyDimensionsTest, ColumnWidthsSetCopyAndPaste)
{
    checkSetCopyPaste<Spreadsheet::PropertyColumnWidths>();
}

TEST_F(SpreadsheetPropertyDimensionsTest, RowHeightsSetCopyAndPaste)
{
    checkSetCopyPaste<Spreadsheet::PropertyRowHeights>();
}

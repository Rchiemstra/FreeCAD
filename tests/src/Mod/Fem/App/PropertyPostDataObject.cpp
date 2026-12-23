// SPDX-License-Identifier: LGPL-2.1-or-later

#include <gtest/gtest.h>
#include <memory>

#include <vtkNew.h>
#include <vtkPoints.h>
#include <vtkUnstructuredGrid.h>

#include <Mod/Fem/App/PropertyPostDataObject.h>
#include "src/App/InitApplication.h"

class FemPostDataPropertyTest: public ::testing::Test
{
protected:
    static void SetUpTestSuite() { tests::initApplication(); }
};

TEST_F(FemPostDataPropertyTest, SetScaleCopyAndPaste)
{
    vtkNew<vtkPoints> points;
    points->InsertNextPoint(1.0, 2.0, 3.0);
    points->InsertNextPoint(-1.0, 0.0, 4.0);
    vtkNew<vtkUnstructuredGrid> grid;
    grid->SetPoints(points);

    Fem::PropertyPostDataObject source;
    source.setValue(grid.GetPointer());
    auto* stored = vtkUnstructuredGrid::SafeDownCast(source.getValue());
    ASSERT_NE(stored, nullptr);
    ASSERT_EQ(stored->GetNumberOfPoints(), 2);
    EXPECT_NE(stored, grid.GetPointer());
    source.scale(2.0);
    double point[3];
    stored->GetPoint(0, point);
    EXPECT_DOUBLE_EQ(point[0], 2.0);
    EXPECT_DOUBLE_EQ(point[1], 4.0);
    EXPECT_DOUBLE_EQ(point[2], 6.0);
    grid->GetPoint(0, point);
    EXPECT_DOUBLE_EQ(point[2], 3.0);

    std::unique_ptr<App::Property> copy(source.Copy());
    Fem::PropertyPostDataObject target;
    target.Paste(*copy);
    auto* pasted = vtkUnstructuredGrid::SafeDownCast(target.getValue());
    ASSERT_NE(pasted, nullptr);
    EXPECT_EQ(pasted->GetNumberOfPoints(), 2);
    pasted->GetPoint(0, point);
    EXPECT_DOUBLE_EQ(point[2], 6.0);
    source.setValue(nullptr);
    EXPECT_EQ(source.getValue(), nullptr);
    EXPECT_EQ(pasted->GetNumberOfPoints(), 2);
}

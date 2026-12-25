// SPDX-License-Identifier: LGPL-2.1-or-later

#include <gtest/gtest.h>
#include <memory>
#include <vector>

#include <Mod/TechDraw/App/CenterLine.h>
#include <Mod/TechDraw/App/Cosmetic.h>
#include <Mod/TechDraw/App/CosmeticVertex.h>
#include <Mod/TechDraw/App/PropertyCenterLineList.h>
#include <Mod/TechDraw/App/PropertyCosmeticEdgeList.h>
#include <Mod/TechDraw/App/PropertyCosmeticVertexList.h>
#include <Mod/TechDraw/App/PropertyGeomFormatList.h>
#include "src/App/InitApplication.h"

class TechDrawPropertyListsTest: public ::testing::Test
{
protected:
    static void SetUpTestSuite() { tests::initApplication(); }
};

template<typename Property, typename Element>
void checkSetCopyPaste()
{
    Element first;
    Element second;
    Property source;
    source.setValue(&first);
    EXPECT_EQ(source.getSize(), 1);
    source.setValues(std::vector<Element*> {&first, &second});
    EXPECT_EQ(source.getSize(), 2);
    std::unique_ptr<App::Property> copy(source.Copy());
    auto* typedCopy = dynamic_cast<Property*>(copy.get());
    ASSERT_NE(typedCopy, nullptr);
    EXPECT_EQ(typedCopy->getSize(), 2);
    Property target;
    target.Paste(*copy);
    EXPECT_EQ(target.getSize(), 2);
    target.setValues({});
    EXPECT_EQ(target.getSize(), 0);
    EXPECT_EQ(source.getSize(), 2);
}

TEST_F(TechDrawPropertyListsTest, CenterLinesSetCopyAndPaste)
{
    checkSetCopyPaste<TechDraw::PropertyCenterLineList, TechDraw::CenterLine>();
}

TEST_F(TechDrawPropertyListsTest, CosmeticEdgesSetCopyAndPaste)
{
    checkSetCopyPaste<TechDraw::PropertyCosmeticEdgeList, TechDraw::CosmeticEdge>();
}

TEST_F(TechDrawPropertyListsTest, CosmeticVerticesSetCopyAndPaste)
{
    checkSetCopyPaste<TechDraw::PropertyCosmeticVertexList, TechDraw::CosmeticVertex>();
}

TEST_F(TechDrawPropertyListsTest, GeometryFormatsSetCopyAndPaste)
{
    checkSetCopyPaste<TechDraw::PropertyGeomFormatList, TechDraw::GeomFormat>();
}

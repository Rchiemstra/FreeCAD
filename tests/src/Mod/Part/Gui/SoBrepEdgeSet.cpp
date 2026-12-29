// SPDX-License-Identifier: LGPL-2.1-or-later

#include <gtest/gtest.h>

#include <Inventor/SbBox3f.h>
#include <Inventor/SbViewportRegion.h>
#include <Inventor/SoDB.h>
#include <Inventor/SoInteraction.h>
#include <Inventor/actions/SoGetBoundingBoxAction.h>
#include <Inventor/details/SoLineDetail.h>
#include <Inventor/nodes/SoCoordinate3.h>

#include <Base/Color.h>
#include <Gui/Selection/SoFCUnifiedSelection.h>
#include <Mod/Part/Gui/SoBrepEdgeSet.h>
#include <src/App/InitApplication.h>


class SoBrepEdgeSetMappingTest: public ::testing::Test
{
protected:
    static void SetUpTestSuite()
    {
        tests::initApplication();
        SoDB::init();
        SoInteraction::init();
        if (PartGui::SoBrepEdgeSet::getClassTypeId().isBad()) {
            PartGui::SoBrepEdgeSet::initClass();
        }
        if (Gui::SoFCSeparator::getClassTypeId().isBad()) {
            Gui::SoFCSeparator::initClass();
        }
        if (Gui::SoFCSelectionRoot::getClassTypeId().isBad()) {
            Gui::SoFCSelectionRoot::initClass();
        }
        if (Gui::SoHighlightElementAction::getClassTypeId().isBad()) {
            Gui::SoHighlightElementAction::initClass();
        }
        if (Gui::SoSelectionElementAction::getClassTypeId().isBad()) {
            Gui::SoSelectionElementAction::initClass();
        }
    }

    void SetUp() override
    {
        edgeSet = new PartGui::SoBrepEdgeSet;
        edgeSet->ref();
    }

    void TearDown() override
    {
        edgeSet->unref();
    }

    PartGui::SoBrepEdgeSet* edgeSet {};
};

TEST_F(SoBrepEdgeSetMappingTest, sparseMapping)
{
    // Edge2 has no rendered polyline. Rendered lines 0, 1 and 2
    // correspond to topological Edge1, Edge3 and Edge4.
    edgeSet->setEdgeMapping({1, 3, 4});

    EXPECT_EQ(edgeSet->edgeIndexFromLine(0), 1);
    EXPECT_EQ(edgeSet->edgeIndexFromLine(1), 3);
    EXPECT_EQ(edgeSet->edgeIndexFromLine(2), 4);

    EXPECT_EQ(edgeSet->lineIndexFromEdge(1), 0);
    EXPECT_EQ(edgeSet->lineIndexFromEdge(3), 1);
    EXPECT_EQ(edgeSet->lineIndexFromEdge(4), 2);
}

TEST_F(SoBrepEdgeSetMappingTest, skippedEdgeHasNoRenderedLine)
{
    edgeSet->setEdgeMapping({1, 3, 4});

    // Regression case: Edge2 must not fall back to line 1,
    // since line 1 belongs to Edge3.
    EXPECT_EQ(edgeSet->lineIndexFromEdge(2), PartGui::SoBrepEdgeSet::InvalidLine);
}

TEST_F(SoBrepEdgeSetMappingTest, emptyMappingHasNoRenderedEdges)
{
    edgeSet->setEdgeMapping({});

    EXPECT_EQ(edgeSet->lineIndexFromEdge(1), PartGui::SoBrepEdgeSet::InvalidLine);
}

TEST_F(SoBrepEdgeSetMappingTest, edgeBeyondMappingHasNoRenderedLine)
{
    edgeSet->setEdgeMapping({1, 3, 4});

    EXPECT_EQ(edgeSet->lineIndexFromEdge(5), PartGui::SoBrepEdgeSet::InvalidLine);
    EXPECT_EQ(edgeSet->lineIndexFromEdge(0), PartGui::SoBrepEdgeSet::InvalidLine);
    EXPECT_EQ(edgeSet->lineIndexFromEdge(-1), PartGui::SoBrepEdgeSet::InvalidLine);
}

TEST_F(SoBrepEdgeSetMappingTest, lineBeyondMappingHasNoEdge)
{
    edgeSet->setEdgeMapping({1, 3, 4});

    EXPECT_EQ(edgeSet->edgeIndexFromLine(3), 0);
    EXPECT_EQ(edgeSet->edgeIndexFromLine(-1), 0);
}

TEST_F(SoBrepEdgeSetMappingTest, withoutMappingFallsBackToOneLinePerEdge)
{
    // Before the geometry is built there is no mapping, so the historical
    // assumption that line N is edge N + 1 is kept.
    EXPECT_EQ(edgeSet->edgeIndexFromLine(0), 1);
    EXPECT_EQ(edgeSet->edgeIndexFromLine(41), 42);
    EXPECT_EQ(edgeSet->lineIndexFromEdge(1), 0);
    EXPECT_EQ(edgeSet->lineIndexFromEdge(42), 41);
}

TEST_F(SoBrepEdgeSetMappingTest, mappingRoundTrips)
{
    const std::vector<int> lineToEdge {2, 5, 6, 9};
    edgeSet->setEdgeMapping(lineToEdge);

    for (int line = 0; line < static_cast<int>(lineToEdge.size()); ++line) {
        const int edge = edgeSet->edgeIndexFromLine(line);
        EXPECT_EQ(edge, lineToEdge[static_cast<size_t>(line)]);
        EXPECT_EQ(edgeSet->lineIndexFromEdge(edge), line);
    }
}

TEST_F(SoBrepEdgeSetMappingTest, remappingReplacesThePreviousMapping)
{
    edgeSet->setEdgeMapping({1, 3, 4});
    ASSERT_EQ(edgeSet->lineIndexFromEdge(3), 1);

    // A recompute can change which edges produce a polyline.
    edgeSet->setEdgeMapping({2, 3});

    EXPECT_EQ(edgeSet->lineIndexFromEdge(2), 0);
    EXPECT_EQ(edgeSet->lineIndexFromEdge(3), 1);
    EXPECT_EQ(edgeSet->lineIndexFromEdge(1), PartGui::SoBrepEdgeSet::InvalidLine);
    EXPECT_EQ(edgeSet->lineIndexFromEdge(4), PartGui::SoBrepEdgeSet::InvalidLine);
}

TEST_F(SoBrepEdgeSetMappingTest, nestedSelectionContextCopyPreservesEdgeFilter)
{
    auto* coords = new SoCoordinate3;
    coords->point.setNum(4);
    coords->point.set1Value(0, 0.0f, 0.0f, 0.0f);
    coords->point.set1Value(1, 10.0f, 0.0f, 0.0f);
    coords->point.set1Value(2, 0.0f, 20.0f, 0.0f);
    coords->point.set1Value(3, 0.0f, 0.0f, 30.0f);

    edgeSet->coordIndex.setNum(6);
    edgeSet->coordIndex.set1Value(0, 0);
    edgeSet->coordIndex.set1Value(1, 1);
    edgeSet->coordIndex.set1Value(2, -1);
    edgeSet->coordIndex.set1Value(3, 2);
    edgeSet->coordIndex.set1Value(4, 3);
    edgeSet->coordIndex.set1Value(5, -1);

    auto* outer = new Gui::SoFCSelectionRoot;
    outer->ref();
    auto* inner = new Gui::SoFCSelectionRoot;
    outer->addChild(inner);
    inner->addChild(coords);
    inner->addChild(edgeSet);

    SoLineDetail lineDetail;
    lineDetail.setLineIndex(0);
    Gui::SoSelectionElementAction append(Gui::SoSelectionElementAction::Append, true);
    append.setElement(&lineDetail);
    append.setColor(SbColor(1.0f, 0.0f, 0.0f));
    append.apply(outer);
    append.apply(inner);

    Gui::SoSelectionElementAction outerColor(Gui::SoSelectionElementAction::Color, true);
    outerColor.setColors({{"Edge1", Base::Color(1.0f, 0.0f, 0.0f)}});
    outerColor.apply(outer);

    Gui::SoSelectionElementAction innerColor(Gui::SoSelectionElementAction::Color, true);
    innerColor.setColors({{"Edge2", Base::Color(0.0f, 0.0f, 1.0f)}});
    innerColor.apply(inner);

    SoGetBoundingBoxAction bboxAction(SbViewportRegion(100, 100));
    bboxAction.apply(outer);
    const SbBox3f box = bboxAction.getBoundingBox();
    ASSERT_FALSE(box.isEmpty());
    const SbVec3f min = box.getMin();
    const SbVec3f max = box.getMax();
    EXPECT_NEAR(min[0], 0.0f, 1.0e-5f);
    EXPECT_NEAR(max[0], 10.0f, 1.0e-5f);
    EXPECT_NEAR(min[1], 0.0f, 1.0e-5f);
    EXPECT_NEAR(max[1], 0.0f, 1.0e-5f);
    EXPECT_NEAR(min[2], 0.0f, 1.0e-5f);
    EXPECT_NEAR(max[2], 0.0f, 1.0e-5f);

    outer->unref();
}

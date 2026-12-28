// SPDX-License-Identifier: LGPL-2.1-or-later

#include <cmath>

#include <gtest/gtest.h>

#include <QApplication>
#include <QScopeGuard>

#include <Inventor/actions/SoSearchAction.h>
#include <Inventor/nodes/SoFaceSet.h>
#include <Inventor/nodes/SoVertexProperty.h>

#include <Gui/Inventor/SoFCBackgroundGradient.h>
#include "QtApplicationEnvironment.h"

namespace
{
class TestGradient: public Gui::SoFCBackgroundGradient
{
public:
    using Gui::SoFCBackgroundGradient::prepareScreenSpaceGeometry;
};

class SoFCBackgroundGradientTest: public ::testing::Test
{
protected:
    static void SetUpTestSuite()
    {
        if (qgetenv("QT_QPA_PLATFORM").isEmpty()) {
            qputenv("QT_QPA_PLATFORM", "offscreen");
        }
        Gui::Test::ensureGuiApplication();
    }
};
}  // namespace

TEST_F(SoFCBackgroundGradientTest, radialMidColorRingIsCircular)
{
    auto* gradient = new TestGradient;
    gradient->ref();
    const auto cleanup = qScopeGuard([gradient] { gradient->unref(); });
    gradient->setGradient(Gui::SoFCBackgroundGradient::RADIAL);
    const SbColor mid(0.0F, 1.0F, 0.0F);
    const SbColor outer(0.0F, 0.0F, 1.0F);
    gradient->setColorGradient(SbColor(1.0F, 0.0F, 0.0F), outer, mid);
    gradient->prepareScreenSpaceGeometry(nullptr);

    SoSearchAction search;
    search.setType(SoFaceSet::getClassTypeId());
    search.setInterest(SoSearchAction::ALL);
    search.setSearchingAll(TRUE);
    search.apply(gradient);
    SoVertexProperty* ring = nullptr;
    for (int i = 0; i < search.getPaths().getLength(); ++i) {
        auto* faces = static_cast<SoFaceSet*>(search.getPaths()[i]->getTail());
        auto* vertices = static_cast<SoVertexProperty*>(faces->vertexProperty.getValue());
        if (!vertices) {
            continue;
        }
        bool hasMid = false;
        bool hasOuter = false;
        for (int j = 0; j < vertices->orderedRGBA.getNum(); ++j) {
            hasMid |= vertices->orderedRGBA[j] == mid.getPackedValue();
            hasOuter |= vertices->orderedRGBA[j] == outer.getPackedValue();
        }
        if (hasMid && hasOuter) {
            ASSERT_EQ(ring, nullptr);
            ring = vertices;
        }
    }
    ASSERT_NE(ring, nullptr);
    ASSERT_EQ(ring->vertex.getNum(), ring->orderedRGBA.getNum());
    int innerCount = 0;
    float xAxisRadius = -1.0F;
    float yAxisRadius = -1.0F;
    for (int i = 0; i < ring->vertex.getNum(); ++i) {
        if (ring->orderedRGBA[i] != mid.getPackedValue()) {
            continue;
        }
        const SbVec3f& point = ring->vertex[i];
        EXPECT_NEAR(point[0] * point[0] + point[1] * point[1], 0.5F, 1.0e-5F);
        if (point[0] > 0.0F && std::abs(point[1]) < 1.0e-5F) {
            xAxisRadius = std::abs(point[0]);
        }
        if (point[1] > 0.0F && std::abs(point[0]) < 1.0e-5F) {
            yAxisRadius = std::abs(point[1]);
        }
        ++innerCount;
    }
    EXPECT_GT(innerCount, 0);
    ASSERT_GT(xAxisRadius, 0.0F);
    ASSERT_GT(yAxisRadius, 0.0F);
    EXPECT_NEAR(xAxisRadius, yAxisRadius, 1.0e-5F);
}

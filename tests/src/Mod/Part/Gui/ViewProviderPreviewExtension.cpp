// SPDX-License-Identifier: LGPL-2.1-or-later

#include <gtest/gtest.h>

#include <BRepPrimAPI_MakeBox.hxx>

#include <Inventor/SoDB.h>
#include <Inventor/SoInteraction.h>
#include <Inventor/errors/SoDebugError.h>
#include <Inventor/nodes/SoSeparator.h>

#include <Gui/Inventor/So3DAnnotation.h>
#include <Mod/Part/Gui/SoBrepEdgeSet.h>
#include <Mod/Part/Gui/SoBrepFaceSet.h>
#include <Mod/Part/Gui/SoBrepPointSet.h>
#include <Mod/Part/Gui/ViewProviderExt.h>
#include <Mod/Part/Gui/ViewProviderPreviewExtension.h>
#include <Mod/Part/Gui/ViewProviderPreviewExtensionInternal.h>

using namespace PartGui::PreviewExtensionInternal;

namespace
{

int coinErrors = 0;

void countCoinError(const SoError* /*error*/, void* /*data*/)
{
    ++coinErrors;
}

}  // namespace

class PreviewRootTest: public ::testing::Test
{
protected:
    static void SetUpTestSuite()
    {
        SoDB::init();
    }

    void SetUp() override
    {
        annotation = new SoSeparator;
        annotation->ref();
        previewRoot = new SoSeparator;
        previewRoot->ref();
        coinErrors = 0;
        previousHandler = SoDebugError::getHandlerCallback();
        previousData = SoDebugError::getHandlerData();
        SoDebugError::setHandlerCallback(countCoinError, nullptr);
    }

    void TearDown() override
    {
        SoDebugError::setHandlerCallback(previousHandler, previousData);
        previewRoot->unref();
        annotation->unref();
    }

    SoSeparator* annotation {};
    SoSeparator* previewRoot {};
    SoErrorCB* previousHandler {};
    void* previousData {};
};

TEST_F(PreviewRootTest, attachAndDetachRoundTrip)
{
    attachPreviewRoot(annotation, previewRoot);
    attachPreviewRoot(annotation, previewRoot);
    EXPECT_EQ(annotation->getNumChildren(), 1);

    detachPreviewRoot(annotation, previewRoot);
    EXPECT_EQ(annotation->findChild(previewRoot), -1);
    EXPECT_EQ(coinErrors, 0);
}

// Deleting a feature whose preview was never shown (undo of its creation,
// closing the document) detaches a root that was never attached.
TEST_F(PreviewRootTest, detachingAnUnattachedRootPostsNoCoinError)
{
    detachPreviewRoot(annotation, previewRoot);
    detachPreviewRoot(annotation, previewRoot);

    EXPECT_EQ(annotation->getNumChildren(), 0);
    EXPECT_EQ(coinErrors, 0);
}

TEST_F(PreviewRootTest, missingAnnotationIsIgnored)
{
    attachPreviewRoot(nullptr, previewRoot);
    detachPreviewRoot(nullptr, previewRoot);

    EXPECT_EQ(coinErrors, 0);
}

TEST(PreviewShapeTest, geometryHasOneZeroMaterialIndexPerLine)
{
    if (!SoDB::isInitialized()) {
        SoDB::init();
    }
    SoInteraction::init();
    if (PartGui::SoBrepFaceSet::getClassTypeId().isBad()) {
        PartGui::SoBrepFaceSet::initClass();
    }
    if (PartGui::SoBrepEdgeSet::getClassTypeId().isBad()) {
        PartGui::SoBrepEdgeSet::initClass();
    }
    if (PartGui::SoBrepPointSet::getClassTypeId().isBad()) {
        PartGui::SoBrepPointSet::initClass();
    }
    if (PartGui::SoFCShape::getClassTypeId().isBad()) {
        PartGui::SoFCShape::initClass();
    }
    if (Gui::So3DAnnotation::getClassTypeId().isBad()) {
        Gui::So3DAnnotation::initClass();
    }
    if (PartGui::SoPreviewShape::getClassTypeId().isBad()) {
        PartGui::SoPreviewShape::initClass();
    }

    auto* preview = new PartGui::SoPreviewShape;
    preview->ref();
    PartGui::ViewProviderPartExt::setupCoinGeometry(
        BRepPrimAPI_MakeBox(1.0, 2.0, 3.0).Shape(), preview, 0.2, 28.65);
    int lineCount = 0;
    for (int i = 0; i < preview->lineset->coordIndex.getNum(); ++i) {
        if (preview->lineset->coordIndex[i] < 0) {
            ++lineCount;
        }
    }
    EXPECT_EQ(lineCount, 12);
    EXPECT_EQ(preview->lineset->materialIndex.getNum(), lineCount);
    for (int i = 0; i < preview->lineset->materialIndex.getNum(); ++i) {
        EXPECT_EQ(preview->lineset->materialIndex[i], 0);
    }
    PartGui::ViewProviderPartExt::setupCoinGeometry(TopoDS_Shape(), preview, 0.2, 28.65);
    EXPECT_EQ(preview->lineset->coordIndex.getNum(), 0);
    EXPECT_EQ(preview->lineset->materialIndex.getNum(), 0);
    preview->unref();
}

// SPDX-License-Identifier: LGPL-2.1-or-later

#include <gtest/gtest.h>

#include <chrono>
#include <stdexcept>

#include <QApplication>
#include <Inventor/nodes/SoClipPlane.h>
#include <Inventor/nodes/SoSeparator.h>
#include <Inventor/nodes/SoSwitch.h>
#include <Inventor/nodes/SoTexture2Transform.h>

#include <App/Application.h>
#include <App/Document.h>
#include <App/GeoFeature.h>
#include <App/PropertyStandard.h>
#include <Base/Interpreter.h>
#include <Base/Tools.h>
#include <Gui/Application.h>
#include <Gui/Document.h>
#include <Gui/ViewProviderGeometryObject.h>
#include "CollaborationGuiTestHelpers.h"
#include "QtApplicationEnvironment.h"

namespace
{

class PartDesignBodyTest: public ::testing::Test
{
protected:
    static void SetUpTestSuite()
    {
        if (qgetenv("QT_QPA_PLATFORM").isEmpty()) {
            qputenv("QT_QPA_PLATFORM", "offscreen");
        }
        Gui::Test::ensureGuiApplication();
        Base::Interpreter().runString("import Part; import PartDesign; import PartDesignGui");
    }

    void SetUp() override
    {
        App::DocumentInitFlags flags;
        flags.createView = false;
        _documentName = App::GetApplication().getUniqueDocumentName("bodyMaterial");
        _document = App::GetApplication().newDocument(_documentName.c_str(), "Body material", flags);
        ASSERT_NE(_document, nullptr);
        Base::Interpreter().runString(
            "doc = App.ActiveDocument\n"
            "body = doc.addObject('PartDesign::Body', 'ColorBody')\n"
            "feature = body.newObject('PartDesign::Feature', 'ColorFeature')\n"
            "feature.Shape = Part.makeBox(10, 10, 10)\n");
        Gui::Test::recomputeWithoutBlockingGui(*_document);
        _guiDocument = Gui::Application::Instance->getDocument(_document);
        ASSERT_NE(_guiDocument, nullptr);
        _body = freecad_cast<App::GeoFeature*>(_document->getObject("ColorBody"));
        ASSERT_NE(_body, nullptr);
        _bodyView = freecad_cast<Gui::ViewProviderGeometryObject*>(
            _guiDocument->getViewProvider(_body));
        _featureView = freecad_cast<Gui::ViewProviderGeometryObject*>(
            _guiDocument->getViewProvider(_document->getObject("ColorFeature")));
        ASSERT_NE(_bodyView, nullptr);
        ASSERT_NE(_featureView, nullptr);
    }

    void TearDown() override
    {
        if (_document && App::GetApplication().getDocument(_documentName.c_str())) {
            App::GetApplication().closeDocument(_documentName.c_str());
            QApplication::processEvents();
        }
    }

    App::Document* _document {nullptr};
    Gui::Document* _guiDocument {nullptr};
    App::GeoFeature* _body {nullptr};
    Gui::ViewProviderGeometryObject* _bodyView {nullptr};
    Gui::ViewProviderGeometryObject* _featureView {nullptr};
    std::string _documentName;
};

class BodyMaterialTest: public PartDesignBodyTest
{
protected:
    void SetUp() override
    {
        PartDesignBodyTest::SetUp();
        if (HasFatalFailure()) {
            return;
        }
        // Use an explicit material rather than the preference-dependent default.
        // In a fresh profile that default matches the empty-material sentinel,
        // which ViewProviderGeometryObject intentionally does not apply.
        auto material = _body->getMaterialAppearance();
        material.diffuseColor = Base::Color(0.4F, 0.5F, 0.6F);
        _body->setMaterialAppearance(material);
        Gui::Test::recomputeWithoutBlockingGui(*_document);
        // Finish setup catch-up before giving the feature its caller-set color.
        _guiDocument->catchUpIdleLivePresentation();
        QApplication::processEvents();
        ASSERT_EQ(_body->getMaterialAppearance().diffuseColor, material.diffuseColor);
        ASSERT_EQ(_bodyView->ShapeAppearance[0].diffuseColor, material.diffuseColor);
        Base::Interpreter().runString("feature.ViewObject.ShapeColor = (1.0, 0.0, 0.0)");
        ASSERT_EQ(_featureView->ShapeAppearance[0].diffuseColor, red);
    }

    App::DocumentCommitResult commit(std::function<void()> callback)
    {
        return Gui::Test::commitCompatibilityMutationWithoutBlockingGui(
            *_document,
            {App::CollaborationCompatibilityScope::Structural, {}, {}},
            std::move(callback));
    }

    const Base::Color red {1.0F, 0.0F, 0.0F};
};

}  // namespace

TEST_F(BodyMaterialTest, callerColorSurvivesHideShowCatchUp)
{
    ASSERT_TRUE(_bodyView->Visibility.getValue());
    ASSERT_TRUE(_bodyView->isShow());
    for (const bool visible : {false, true}) {
        const auto result = commit([&] { _body->Visibility.setValue(visible); });
        ASSERT_TRUE(result.committed()) << result.message;
        // Exercise Document's real deferred-visibility/full-property refresh.
        // The event pump may already have delivered the scheduled catch-up.
        _guiDocument->catchUpIdleLivePresentation();
        EXPECT_EQ(_bodyView->Visibility.getValue(), visible);
        EXPECT_EQ(_bodyView->isShow(), visible);
        EXPECT_EQ(_featureView->ShapeAppearance[0].diffuseColor, red);
    }
}

#if defined(FREECAD_TEST_PARTDESIGN_DATUM_EXTENTS)
TEST_F(PartDesignBodyTest, holeThreadOverlayTracksThreadedPropertyInsideBody)
{
    Base::Interpreter().runString(
        "import Sketcher\n"
        "sketch = doc.addObject('Sketcher::SketchObject', 'HoleSketch')\n"
        "sketch.AttachmentSupport = (doc.XY_Plane, [''])\n"
        "sketch.MapMode = 'FlatFace'\n"
        "sketch.MapReversed = True\n"
        "body.addObject(sketch)\n"
        "sketch.addGeometry(Part.Circle(App.Vector(-5, 5, 0), App.Vector(0, 0, 1), 1), False)\n");
    Gui::Test::recomputeWithoutBlockingGui(*_document);
    Base::Interpreter().runString(
        "hole = doc.addObject('PartDesign::Hole', 'Hole')\n"
        "hole.Profile = sketch\n"
        "body.addObject(hole)\n"
        "hole.ThreadType = 'ISOMetricProfile'\n");
    Gui::Test::recomputeWithoutBlockingGui(*_document);
    auto* hole = _document->getObject("Hole");
    ASSERT_NE(hole, nullptr);
    auto* holeView = _guiDocument->getViewProvider(hole);
    ASSERT_NE(holeView, nullptr);
    auto* threaded = dynamic_cast<App::PropertyBool*>(hole->getPropertyByName("Threaded"));
    auto* cosmetic = dynamic_cast<App::PropertyBool*>(hole->getPropertyByName("CosmeticThread"));
    ASSERT_NE(threaded, nullptr);
    ASSERT_NE(cosmetic, nullptr);
    ASSERT_FALSE(threaded->getValue());
    auto* root = _bodyView->getRoot();
    ASSERT_NE(root, nullptr);
    holeView->updateData(threaded);
    const int withoutOverlay = root->getNumChildren();

    threaded->setValue(true);
    cosmetic->setValue(true);
    Gui::Test::recomputeWithoutBlockingGui(*_document);
    holeView->updateData(threaded);
    ASSERT_EQ(root->getNumChildren(), withoutOverlay + 1);
    auto* overlay = dynamic_cast<SoSwitch*>(root->getChild(withoutOverlay));
    ASSERT_NE(overlay, nullptr);
    ASSERT_EQ(overlay->getNumChildren(), 1);
    auto* separator = dynamic_cast<SoSeparator*>(overlay->getChild(0));
    ASSERT_NE(separator, nullptr);
    // Keep the old subtree alive while checking that replacement releases it.
    separator->ref();
    holeView->updateData(threaded);
    EXPECT_EQ(root->getNumChildren(), withoutOverlay + 1);
    EXPECT_EQ(separator->getRefCount(), 1);
    separator->unref();

    // Retain the current subtree while checking that updates stop using it after removal.
    ASSERT_EQ(root->getNumChildren(), withoutOverlay + 1);
    auto* currentOverlay = dynamic_cast<SoSwitch*>(root->getChild(withoutOverlay));
    ASSERT_NE(currentOverlay, nullptr);
    ASSERT_EQ(currentOverlay->getNumChildren(), 1);
    auto* retired = dynamic_cast<SoSeparator*>(currentOverlay->getChild(0));
    ASSERT_NE(retired, nullptr);
    SoClipPlane* clipper = nullptr;
    SoTexture2Transform* transform = nullptr;
    for (int i = 0; i < retired->getNumChildren(); ++i) {
        auto* child = retired->getChild(i);
        if (auto* node = dynamic_cast<SoClipPlane*>(child)) {
            clipper = node;
        }
        if (auto* node = dynamic_cast<SoTexture2Transform*>(child)) {
            transform = node;
        }
    }
    ASSERT_NE(clipper, nullptr);
    ASSERT_NE(transform, nullptr);
    auto* depth = hole->getPropertyByName("ThreadDepth");
    auto* direction = hole->getPropertyByName("ThreadDirection");
    ASSERT_NE(depth, nullptr);
    ASSERT_NE(direction, nullptr);
    holeView->updateData(depth);
    const SbBool activeClipperValue = clipper->on.getValue();
    retired->ref();
    threaded->setValue(false);
    holeView->updateData(threaded);
    EXPECT_EQ(root->getNumChildren(), withoutOverlay);
    clipper->on = !activeClipperValue;
    transform->scaleFactor.setValue(SbVec2f(7.0F, 9.0F));
    holeView->updateData(depth);
    holeView->updateData(direction);
    EXPECT_EQ(clipper->on.getValue(), !activeClipperValue);
    EXPECT_EQ(transform->scaleFactor.getValue(), SbVec2f(7.0F, 9.0F));
    // Rebind the view provider before the retained subtree is released.
    threaded->setValue(true);
    cosmetic->setValue(true);
    Gui::Test::recomputeWithoutBlockingGui(*_document);
    holeView->updateData(threaded);
    EXPECT_EQ(root->getNumChildren(), withoutOverlay + 1);
    retired->unref();

    // The delete hook removes the hole from its body, but the document still owns it.
    ASSERT_EQ(root->getNumChildren(), withoutOverlay + 1);
    auto* deletingOverlay = dynamic_cast<SoSwitch*>(root->getChild(withoutOverlay));
    ASSERT_NE(deletingOverlay, nullptr);
    ASSERT_EQ(deletingOverlay->getNumChildren(), 1);
    auto* deletingSeparator = dynamic_cast<SoSeparator*>(deletingOverlay->getChild(0));
    ASSERT_NE(deletingSeparator, nullptr);
    deletingSeparator->ref();
    const Base::ScopeGuard releaseSeparator([&] { deletingSeparator->unref(); });
    SoClipPlane* deletingClipper = nullptr;
    SoTexture2Transform* deletingTransform = nullptr;
    for (int i = 0; i < deletingSeparator->getNumChildren(); ++i) {
        auto* child = deletingSeparator->getChild(i);
        if (auto* node = dynamic_cast<SoClipPlane*>(child)) {
            deletingClipper = node;
        }
        if (auto* node = dynamic_cast<SoTexture2Transform*>(child)) {
            deletingTransform = node;
        }
    }
    ASSERT_NE(deletingClipper, nullptr);
    ASSERT_NE(deletingTransform, nullptr);
    ASSERT_TRUE(holeView->onDelete({}));
    EXPECT_EQ(root->getNumChildren(), withoutOverlay);
    ASSERT_EQ(_document->getObject("Hole"), hole);
    const SbBool keptClipperValue = !deletingClipper->on.getValue();
    const SbVec2f keptScale(7.0F, 9.0F);
    deletingClipper->on = keptClipperValue;
    deletingTransform->scaleFactor.setValue(keptScale);
    holeView->updateData(depth);
    holeView->updateData(direction);
    EXPECT_EQ(deletingClipper->on.getValue(), keptClipperValue);
    EXPECT_EQ(deletingTransform->scaleFactor.getValue(), keptScale);
}
#endif

TEST_F(BodyMaterialTest, equalMaterialAssignmentReappliesFeatureColor)
{
    const App::Material material = _body->getMaterialAppearance();
    ASSERT_NE(material.diffuseColor, red);
    // The material dialog writes unconditionally, even for an equal value.
    _body->setMaterialAppearance(material);
    EXPECT_EQ(_featureView->ShapeAppearance[0].diffuseColor, material.diffuseColor);
}

TEST_F(BodyMaterialTest, deferredEqualMaterialAssignmentReappliesFeatureColor)
{
    const App::Material material = _body->getMaterialAppearance();
    ASSERT_NE(material.diffuseColor, red);
    const auto result = commit([&] { _body->setMaterialAppearance(material); });
    ASSERT_TRUE(result.committed()) << result.message;
    _guiDocument->catchUpIdleLivePresentation();
    EXPECT_EQ(_featureView->ShapeAppearance[0].diffuseColor, material.diffuseColor);
}

TEST_F(BodyMaterialTest, changedMaterialAssignmentUpdatesFeatureColor)
{
    App::Material material = _body->getMaterialAppearance();
    material.diffuseColor = Base::Color(0.2F, 0.7F, 0.3F);
    _body->setMaterialAppearance(material);
    EXPECT_EQ(_bodyView->ShapeAppearance[0].diffuseColor, material.diffuseColor);
    EXPECT_EQ(_featureView->ShapeAppearance[0].diffuseColor, material.diffuseColor);
}

TEST_F(BodyMaterialTest, observerEqualMaterialAssignmentDuringCatchUpReappliesFeatureColor)
{
    const App::Material material = _body->getMaterialAppearance();
    ASSERT_NE(material.diffuseColor, red);
    ASSERT_TRUE(_body->Visibility.getValue());
    ASSERT_TRUE(_bodyView->Visibility.getValue());

    // Seed the same out-of-sync mirror that a deferred show leaves behind.
    // Two owner-thread commits with a single catch-up call between them do not
    // guarantee the first mirror ran: catch-up can defer its refresh admission.
    {
        Base::ObjectStatusLocker<App::Property::Status, App::Property> guard(
            App::Property::User1, &_bodyView->Visibility);
        _bodyView->Visibility.setValue(false);
    }
    ASSERT_TRUE(_body->Visibility.getValue());
    ASSERT_FALSE(_bodyView->Visibility.getValue());
    ASSERT_EQ(_featureView->ShapeAppearance[0].diffuseColor, red);
    _guiDocument->noteDeferredVisibilityChange(_bodyView);
    ASSERT_TRUE(_guiDocument->hasDeferredVisibilityChange(_bodyView));
    ASSERT_FALSE(_guiDocument->deferLivePresentationUpdates());

    bool assigned = false;
    fastsignals::scoped_connection observer =
        Gui::Application::Instance->signalChangedObject.connect(
            [&](const Gui::ViewProvider& provider, const App::Property& property) {
                if (&provider == _bodyView && &property == &_bodyView->Visibility
                    && _bodyView->Visibility.getValue() && !assigned
                    && !_guiDocument->deferLivePresentationUpdates()) {
                    assigned = true;
                    _body->setMaterialAppearance(material);
                }
            });
    _guiDocument->catchUpIdleLivePresentation();
    // Refresh admission is nonblocking. If it deferred, let its queued
    // catch-up run and observe the actual notification before asserting.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!assigned && std::chrono::steady_clock::now() < deadline) {
        QApplication::processEvents();
    }
    ASSERT_TRUE(assigned) << "deferred visibility catch-up did not deliver the assignment";
    EXPECT_FALSE(_guiDocument->hasDeferredVisibilityChange(_bodyView));
    EXPECT_TRUE(_bodyView->Visibility.getValue());
    EXPECT_TRUE(_bodyView->isShow());
    EXPECT_EQ(_featureView->ShapeAppearance[0].diffuseColor, material.diffuseColor);
}

TEST_F(BodyMaterialTest, throwingVisibilityCallbackRetainsPendingMaterialAssignment)
{
    const App::Material material = _body->getMaterialAppearance();
    int interruptions = 0;
    fastsignals::scoped_connection observer =
        Gui::Application::Instance->signalChangedObject.connect(
            [&](const Gui::ViewProvider& provider, const App::Property& property) {
                if (&provider == _bodyView && &property == &_bodyView->Visibility
                    && !_guiDocument->deferLivePresentationUpdates()) {
                    ++interruptions;
                    throw std::runtime_error("Interrupted Body visibility catch-up");
                }
            });
    const auto result = commit([&] {
        _body->Visibility.setValue(false);
        _body->setMaterialAppearance(material);
    });
    ASSERT_TRUE(result.committed()) << result.message;
    _guiDocument->catchUpIdleLivePresentation();
    ASSERT_GT(interruptions, 0);
    observer.disconnect();
    // A later refresh must deliver the assignment skipped by the exception.
    _guiDocument->catchUpIdleLivePresentation();
    EXPECT_EQ(_featureView->ShapeAppearance[0].diffuseColor, material.diffuseColor);
}

TEST_F(BodyMaterialTest, equalSyntheticMaterialReplayDoesNotCopyAppearance)
{
    int copies = 0;
    fastsignals::scoped_connection observer =
        Gui::Application::Instance->signalBeforeChangeObject.connect(
            [&](const Gui::ViewProvider& provider, const App::Property& property) {
                if (&provider == _bodyView && &property == &_bodyView->ShapeAppearance) {
                    ++copies;
                }
            });
    _guiDocument->catchUpIdleLivePresentation();
    EXPECT_EQ(copies, 0);
    EXPECT_EQ(_featureView->ShapeAppearance[0].diffuseColor, red);
}

TEST_F(BodyMaterialTest, nestedBeforeChangeViewAssignmentKeepsSyntheticProvenance)
{
    const App::Material material = _body->getMaterialAppearance();
    ASSERT_NE(material.diffuseColor, red);
    bool assigned = false;
    bool nestedAssignmentCopied = false;
    fastsignals::scoped_connection observer =
        Gui::Application::Instance->signalBeforeChangeObject.connect(
            [&](const Gui::ViewProvider& provider, const App::Property& property) {
                if (&provider == _bodyView && &property == &_bodyView->ShapeAppearance
                    && !assigned
                    && !_guiDocument->deferLivePresentationUpdates()) {
                    assigned = true;
                    _bodyView->ShapeAppearance.setValue(material);
                    nestedAssignmentCopied =
                        _featureView->ShapeAppearance[0].diffuseColor == material.diffuseColor;
                    // A later caller override must survive the outer replay.
                    auto appearance = _featureView->ShapeAppearance[0];
                    appearance.diffuseColor = red;
                    _featureView->ShapeAppearance.setValue(appearance);
                }
            });
    for (const bool visible : {false, true}) {
        const auto result = commit([&] { _body->Visibility.setValue(visible); });
        ASSERT_TRUE(result.committed()) << result.message;
        _guiDocument->catchUpIdleLivePresentation();
    }
    ASSERT_TRUE(assigned);
    EXPECT_TRUE(nestedAssignmentCopied);
    EXPECT_EQ(_featureView->ShapeAppearance[0].diffuseColor, red);
}

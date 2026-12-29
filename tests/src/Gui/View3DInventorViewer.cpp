// SPDX-License-Identifier: LGPL-2.1-or-later

#include <gtest/gtest.h>
#include <gtest/gtest-spi.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <string>
#include <utility>

#include <QApplication>
#include <QEvent>
#include <QMdiArea>
#include <QMdiSubWindow>
#include <QScopeGuard>

#include <Inventor/SbBox3f.h>
#include <Inventor/SbRotation.h>
#include <Inventor/SbVec3f.h>
#include <Inventor/SbViewportRegion.h>
#include <Inventor/SoRenderManager.h>
#include <Inventor/events/SoLocation2Event.h>
#include <Inventor/nodes/SoCube.h>
#include <Inventor/nodes/SoOrthographicCamera.h>
#include <Inventor/nodes/SoPerspectiveCamera.h>
#include <Inventor/nodes/SoSeparator.h>
#include <Inventor/nodes/SoTranslation.h>
#include <App/Application.h>
#include <App/Document.h>
#include <Gui/Action.h>
#include <Gui/Application.h>
#include <Gui/Command.h>
#include <Gui/Document.h>
#include <Gui/Inventor/SoFCBoundingBox.h>
#include <Gui/MainWindow.h>
#include <Gui/Navigation/NavigationStyle.h>
#include <Gui/View3DInventor.h>
#include <Gui/View3DInventorViewer.h>
#include <Gui/ViewProvider.h>

#include <Gui/View3DInventorViewerInternal.h>
#include <src/App/InitApplication.h>

namespace
{

TEST(BoundingBoxValidity, rejectsInvertedRanges)
{
    EXPECT_FALSE(Gui::isValidBBox(SbBox3f(1, 0, 0, 0, 1, 1)));
    EXPECT_FALSE(Gui::isValidBBox(SbBox3f(0, 1, 0, 1, 0, 1)));
    EXPECT_FALSE(Gui::isValidBBox(SbBox3f(0, 0, 1, 1, 1, 0)));
    EXPECT_FALSE(Gui::isValidBBox(SbBox3f(0, 1, 1, 1, 0, 0)));
}

TEST(BoundingBoxValidity, acceptsNormalAndRejectsNaN)
{
    EXPECT_TRUE(Gui::isValidBBox(SbBox3f(0, 0, 0, 1, 1, 1)));
    const float nan = std::numeric_limits<float>::quiet_NaN();
    for (int axis = 0; axis < 3; ++axis) {
        SbVec3f minPt(0, 0, 0);
        SbVec3f maxPt(1, 1, 1);
        minPt[axis] = nan;
        EXPECT_FALSE(Gui::isValidBBox(SbBox3f(minPt, maxPt)));
        minPt[axis] = 0;
        maxPt[axis] = nan;
        EXPECT_FALSE(Gui::isValidBBox(SbBox3f(minPt, maxPt)));
    }
}

TEST(PickVolume, rejectsNullCameraAndEmptyFrustum)
{
    EXPECT_FALSE(Gui::View3DInventorViewerInternal::isUsablePickVolume(
        false,
        1024,
        768,
        1.0F,
        1.0F,
        1.0F
    ));
    EXPECT_FALSE(Gui::View3DInventorViewerInternal::isUsablePickVolume(true, 0, 768, 1.0F, 1.0F, 1.0F));
    EXPECT_FALSE(Gui::View3DInventorViewerInternal::isUsablePickVolume(true, 1024, 0, 1.0F, 1.0F, 1.0F));
    EXPECT_FALSE(Gui::View3DInventorViewerInternal::isUsablePickVolume(true, 1024, 768, 0.0F, 1.0F, 1.0F));
    EXPECT_FALSE(Gui::View3DInventorViewerInternal::isUsablePickVolume(true, 1024, 768, 1.0F, 0.0F, 1.0F));
    EXPECT_FALSE(Gui::View3DInventorViewerInternal::isUsablePickVolume(true, 1024, 768, 1.0F, 1.0F, 0.0F));
    EXPECT_FALSE(Gui::View3DInventorViewerInternal::isUsablePickVolume(
        true,
        1024,
        768,
        std::numeric_limits<float>::infinity(),
        1.0F,
        1.0F
    ));
    EXPECT_TRUE(Gui::View3DInventorViewerInternal::isUsablePickExtent(200.0F));
    EXPECT_TRUE(Gui::View3DInventorViewerInternal::isUsablePickExtent(1.1e6F));
    EXPECT_TRUE(Gui::View3DInventorViewerInternal::isUsablePickExtent(1.0e10F));
    EXPECT_TRUE(Gui::View3DInventorViewerInternal::isUsablePickVolume(
        true,
        1024,
        768,
        1.1e6F,
        1.1e6F,
        1.0F
    ));
    EXPECT_TRUE(Gui::View3DInventorViewerInternal::isUsablePickVolume(
        true,
        1024,
        768,
        1.0e10F,
        1.0e10F,
        1.0F
    ));
    EXPECT_FALSE(Gui::View3DInventorViewerInternal::isUsablePickExtent(0.0F));
    EXPECT_TRUE(Gui::View3DInventorViewerInternal::isUsablePickVolume(true, 1024, 768, 1.0F, 1.0F, 1.0F));
}

TEST(PickVolume, infNormalizedPixelConversionIsRejected)
{
    short pixel = 99;
    EXPECT_FALSE(Gui::View3DInventorViewerInternal::finiteNormalizedToShortPixel(
        std::numeric_limits<float>::infinity(),
        1024,
        pixel
    ));
    EXPECT_EQ(pixel, 99);
    EXPECT_TRUE(Gui::View3DInventorViewerInternal::finiteNormalizedToShortPixel(0.5F, 1024, pixel));
    EXPECT_EQ(pixel, 512);
}

TEST(PickVolume, infExtentRecoversToFiniteFallback)
{
    EXPECT_FLOAT_EQ(
        Gui::View3DInventorViewerInternal::recoverPositiveExtent(
            std::numeric_limits<float>::infinity(),
            200.0F
        ),
        200.0F
    );
    EXPECT_FLOAT_EQ(Gui::View3DInventorViewerInternal::recoverPositiveExtent(40.0F, 200.0F), 40.0F);
}

TEST(PickVolume, infOrthographicHeightRecoversToSketchEditFallback)
{
    float recovered = 0.0F;
    EXPECT_TRUE(Gui::View3DInventorViewerInternal::recoveredOrthographicHeight(
        std::numeric_limits<float>::infinity(),
        recovered
    ));
    EXPECT_FLOAT_EQ(recovered, Gui::View3DInventorViewerInternal::sketchEditFallbackHeight);
    EXPECT_TRUE(Gui::View3DInventorViewerInternal::recoveredOrthographicHeight(40.0F, recovered));
    EXPECT_FLOAT_EQ(recovered, 40.0F);
    EXPECT_TRUE(Gui::View3DInventorViewerInternal::recoveredOrthographicHeight(1.0e10F, recovered));
    EXPECT_FLOAT_EQ(recovered, Gui::View3DInventorViewerInternal::sketchEditFallbackHeight);
}

TEST(PickVolume, nanNearDistanceRecoversWithFiniteHeight)
{
    float nearDist = std::numeric_limits<float>::quiet_NaN();
    float farDist = std::numeric_limits<float>::infinity();
    float focalDist = std::numeric_limits<float>::quiet_NaN();
    EXPECT_TRUE(Gui::View3DInventorViewerInternal::recoveredCameraDistances(
        200.0F,
        nearDist,
        farDist,
        focalDist
    ));
    EXPECT_TRUE(std::isfinite(nearDist) && nearDist > 0.0F);
    EXPECT_TRUE(std::isfinite(farDist) && farDist > nearDist);
    EXPECT_TRUE(std::isfinite(focalDist) && focalDist >= nearDist && focalDist <= farDist);
}

TEST(DetachedNavigationRedraw, dockedViewFailsDetachedRequirementAsExpected)
{
    EXPECT_NONFATAL_FAILURE(
        EXPECT_TRUE(Gui::View3DInventorViewerInternal::requestDetachedNavigationRedraw(
            true,
            true,
            true,
            false,
            [] {}
        )),
        ""
    );
}

TEST(DetachedNavigationRedraw, requestsGuardedRedrawForCameraDrag)
{
    int redrawRequests = 0;

    EXPECT_TRUE(Gui::View3DInventorViewerInternal::requestDetachedNavigationRedraw(
        true,
        true,
        true,
        true,
        [&redrawRequests] {
            ++redrawRequests;
        }
    ));
    EXPECT_EQ(redrawRequests, 1);
}

TEST(DetachedNavigationRedraw, ignoresEventsThatAreNotDetachedCameraDrags)
{
    struct EventState
    {
        bool eventProcessed;
        bool cameraNavigationActive;
        bool isLocationEvent;
        bool isDetachedView;
    };

    constexpr std::array<EventState, 4> ignoredEvents {{
        {false, true, true, true},
        {true, false, true, true},
        {true, true, false, true},
        {true, true, true, false},
    }};

    for (const auto& event : ignoredEvents) {
        int redrawRequests = 0;
        EXPECT_FALSE(Gui::View3DInventorViewerInternal::requestDetachedNavigationRedraw(
            event.eventProcessed,
            event.cameraNavigationActive,
            event.isLocationEvent,
            event.isDetachedView,
            [&redrawRequests] {
                ++redrawRequests;
            }
        ));
        EXPECT_EQ(redrawRequests, 0);
    }
}

}  // namespace

namespace
{

class CameraCommandState: public ::testing::Test
{
protected:
    static void SetUpTestSuite()
    {
        if (qgetenv("QT_QPA_PLATFORM").isEmpty()) {
            qputenv("QT_QPA_PLATFORM", "offscreen");
        }
        if (!QApplication::instance()) {
            static int argc = 1;
            static char name[] = "CameraCommandState";
            static char* argv[] = {name, nullptr};
            new QApplication(argc, argv);
        }
        tests::initApplication();
        if (!Gui::Application::Instance) {
            Gui::Application::initApplication();
            Gui::Application::initOpenInventor();
            new Gui::Application(true);
        }
        if (!Gui::MainWindow::getInstance()) {
            new Gui::MainWindow();
        }
    }

    void SetUp() override
    {
        App::DocumentInitFlags flags;
        flags.createView = false;
        name = App::GetApplication().getUniqueDocumentName("CameraCommandState");
        auto* document = App::GetApplication().newDocument(name.c_str(), "camera", flags);
        auto* guiDocument = Gui::Application::Instance->getDocument(document);
        ASSERT_NE(guiDocument, nullptr);
        view = dynamic_cast<Gui::View3DInventor*>(
            guiDocument->createView(Gui::View3DInventor::getClassTypeId()));
        ASSERT_NE(view, nullptr);
        Gui::getMainWindow()->setActiveWindow(view);
        QApplication::processEvents();
        ASSERT_EQ(Gui::getMainWindow()->activeWindow(), view);
    }

    void TearDown() override
    {
        EXPECT_TRUE(App::GetApplication().closeDocument(name.c_str()));
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        QApplication::processEvents();
    }

    std::string name;
    Gui::View3DInventor* view {nullptr};
};

}  // namespace

TEST_F(CameraCommandState, maximizedViewTracksSmallMdiViewport)
{
    auto* window = Gui::getMainWindow();
    auto* area = window->getMdiArea();
    auto* sub = qobject_cast<QMdiSubWindow*>(view->parentWidget());
    ASSERT_NE(sub, nullptr);
    const auto minimum = area->minimumSize();
    const auto maximum = area->maximumSize();
    const auto mode = area->viewMode();
    const bool visible = window->isVisible();
    const auto restore = qScopeGuard([&] {
        window->setVisible(visible);
        area->setMinimumSize(minimum);
        area->setMaximumSize(maximum);
        area->setViewMode(mode);
    });

    area->setViewMode(QMdiArea::TabbedView);
    window->show();
    sub->showMaximized();
    for (const QSize size : {QSize(640, 480), QSize(320, 180), QSize(640, 480)}) {
        area->setFixedSize(size);
        QApplication::processEvents();
        EXPECT_EQ(view->size(), area->viewport()->size());
        EXPECT_EQ(view->visibleRegion().boundingRect().size(), view->size());
    }
}

TEST_F(CameraCommandState, refreshPreservesCameraAndExplicitTriggerStillChangesProjection)
{
    const auto perspective = SoPerspectiveCamera::getClassTypeId();
    const auto orthographic = SoOrthographicCamera::getClassTypeId();
    for (const bool usePerspective : {false, true}) {
        const char* commandName = usePerspective ? "Std_PerspectiveCamera" : "Std_OrthographicCamera";
        SCOPED_TRACE(commandName);
        auto* command = Gui::Application::Instance->commandManager().getCommandByName(commandName);
        ASSERT_NE(command, nullptr);
        command->initAction();
        auto* action = command->getAction();
        ASSERT_NE(action, nullptr);
        const auto type = usePerspective ? perspective : orthographic;
        view->getViewer()->setCameraType(type);
        // Force state synchronization while keeping the authored camera independent.
        action->setBlockedChecked(false);
        auto* camera = view->getViewer()->getCamera();
        ASSERT_NE(camera, nullptr);
        camera->position = SbVec3f(101.0F, 202.0F, 303.0F);
        camera->orientation = SbRotation::identity();
        camera->aspectRatio = 1.25F;
        camera->viewportMapping = SoCamera::CROP_VIEWPORT_NO_FRAME;
        camera->nearDistance = 1.0F;
        camera->farDistance = 1000.0F;
        camera->focalDistance = 32.0F;
        if (usePerspective) {
            static_cast<SoPerspectiveCamera*>(camera)->heightAngle = 0.5F;
        }
        else {
            static_cast<SoOrthographicCamera*>(camera)->height = 42.0F;
        }
        const std::string before = view->getCamera();
        int toggles = 0;
        const auto connection = QObject::connect(action->action(), &QAction::toggled,
                                                  [&] { ++toggles; });
        const auto disconnect = qScopeGuard([&] { QObject::disconnect(connection); });
        command->testActive();
        EXPECT_TRUE(action->isChecked());
        EXPECT_EQ(view->getCamera(), before) << "refresh executed the projection command";
        EXPECT_EQ(toggles, 0) << "refresh emitted an activation signal";

        // The user-triggered path must still perform the projection change.
        view->getViewer()->setCameraType(usePerspective ? orthographic : perspective);
        action->setBlockedChecked(false);
        action->action()->trigger();
        EXPECT_EQ(view->getViewer()->getCamera()->getTypeId(), type);
    }
}

class ViewportPoint: public CameraCommandState
{
protected:
    void useCamera(SoType type)
    {
        view->getViewer()->setCameraType(type);
        auto* camera = view->getViewer()->getCamera();
        ASSERT_NE(camera, nullptr);
        camera->position = SbVec3f(0.0F, 0.0F, 10.0F);
        camera->orientation = SbRotation::identity();
        camera->nearDistance = 1.0F;
        camera->farDistance = 100.0F;
        camera->focalDistance = 10.0F;
        if (type == SoOrthographicCamera::getClassTypeId()) {
            static_cast<SoOrthographicCamera*>(camera)->height = 10.0F;
        }
    }

    void useViewSize(short width, short height)
    {
        view->getViewer()->getSoRenderManager()->setViewportRegion(SbViewportRegion(width, height));
    }
};

TEST_F(ViewportPoint, cameraHeightFillsTheShorterSide)
{
    useCamera(SoOrthographicCamera::getClassTypeId());
    // The camera height is 10, so one unit is 40 pixels in both views.
    for (const auto& [width, height] : {std::pair<short, short> {800, 400}, {400, 800}}) {
        SCOPED_TRACE(::testing::Message() << width << " x " << height);
        useViewSize(width, height);
        const SbVec2s pixel = view->getViewer()->getPointOnViewport(SbVec3f(2.5F, 4.0F, 0.0F));
        EXPECT_NEAR(pixel[0], width / 2 + 100, 1);
        EXPECT_NEAR(pixel[1], height / 2 + 160, 1);
    }
}

TEST_F(ViewportPoint, pixelIsTheSameAfterRoundTrip)
{
    const auto* viewer = view->getViewer();
    for (const auto type :
         {SoOrthographicCamera::getClassTypeId(), SoPerspectiveCamera::getClassTypeId()}) {
        useCamera(type);
        for (const auto& [width, height] :
             {std::pair<short, short> {900, 400}, {500, 500}, {400, 900}}) {
            useViewSize(width, height);
            for (const auto& [column, row] : {std::pair {1, 1}, {2, 2}, {3, 1}, {1, 3}}) {
                const SbVec2s pixel(
                    static_cast<short>(width * column / 4),
                    static_cast<short>(height * row / 4)
                );
                SCOPED_TRACE(
                    ::testing::Message() << type.getName().getString() << ", view " << width << " x "
                                         << height << ", pixel " << pixel[0] << ", " << pixel[1]
                );
                const SbVec2s result = viewer->getPointOnViewport(viewer->getPointOnFocalPlane(pixel));
                EXPECT_NEAR(result[0], pixel[0], 1);
                EXPECT_NEAR(result[1], pixel[1], 1);
            }
        }
    }
}

namespace
{
class CursorNavigationStyle: public Gui::NavigationStyle
{
public:
    void saveCursor(const SoEvent* event)
    {
        saveCursorPosition(event);
    }

    SbVec2s cursorPosition() const
    {
        return localPos;
    }
};

class FixedBoxProvider: public Gui::ViewProvider
{
public:
    FixedBoxProvider()
    {
        root = new SoSeparator;
        root->ref();
        auto* translation = new SoTranslation;
        translation->translation.setValue(2.5F, 2.5F, 0.0F);
        auto* cube = new SoCube;
        root->addChild(translation);
        root->addChild(cube);
    }

    ~FixedBoxProvider() override
    {
        root->unref();
    }

    SoSeparator* getRoot() const override
    {
        return root;
    }

private:
    SoSeparator* root {nullptr};
};

class NavigationRotationCenter: public ViewportPoint
{
protected:
    static std::pair<float, float> visibleExtent(short width, short height)
    {
        const float ratio = static_cast<float>(width) / static_cast<float>(height);
        const float widthSpan = 10.0F * std::max(1.0F, ratio);
        const float heightSpan = 10.0F * std::max(1.0F, 1.0F / ratio);
        return {widthSpan, heightSpan};
    }
};

TEST_F(NavigationRotationCenter, focalPointAtCursorUsesAdjustedViewVolume)
{
    useCamera(SoOrthographicCamera::getClassTypeId());
    CursorNavigationStyle style;
    style.setViewer(view->getViewer());
    style.setRotationCenterMode(Gui::NavigationStyle::RotationCenterMode::FocalPointAtCursor);

    for (const auto& [width, height] :
         {std::pair<short, short> {400, 800}, {400, 400}, {800, 400}}) {
        SCOPED_TRACE(::testing::Message() << width << " x " << height);
        useViewSize(width, height);
        SoLocation2Event event;
        event.setPosition(
            SbVec2s(static_cast<short>(width * 3 / 4), static_cast<short>(height * 3 / 4))
        );
        style.saveCursor(&event);

        SbBool found = false;
        const SbVec3f center = style.getRotationCenter(found);
        ASSERT_TRUE(found);
        const auto [widthSpan, heightSpan] = visibleExtent(width, height);
        EXPECT_NEAR(center[0], 0.25F * widthSpan, 1.0e-4F);
        EXPECT_NEAR(center[1], 0.25F * heightSpan, 1.0e-4F);
        EXPECT_NEAR(center[2], 0.0F, 1.0e-4F);
    }
}

TEST_F(NavigationRotationCenter, boundingBoxCenterProjectionUsesAdjustedViewVolume)
{
    useCamera(SoOrthographicCamera::getClassTypeId());
    if (Gui::ViewProvider::getClassTypeId().isBad()) {
        Gui::ViewProvider::init();
    }

    FixedBoxProvider provider;
    auto* viewer = view->getViewer();
    viewer->addViewProvider(&provider);
    const auto removeProvider = qScopeGuard([&] { viewer->removeViewProvider(&provider); });

    CursorNavigationStyle style;
    style.setViewer(viewer);
    style.setRotationCenterMode(Gui::NavigationStyle::RotationCenterMode::BoundingBoxCenter);

    for (const auto& [width, height] :
         {std::pair<short, short> {400, 800}, {400, 400}, {800, 400}}) {
        SCOPED_TRACE(::testing::Message() << width << " x " << height);
        useViewSize(width, height);
        SoLocation2Event event;
        event.setPosition(SbVec2s(width / 2, height / 2));
        style.saveCursor(&event);

        SbBool found = false;
        const SbVec3f center = style.getRotationCenter(found);
        ASSERT_TRUE(found);
        EXPECT_NEAR(center[0], 2.5F, 1.0e-4F);
        EXPECT_NEAR(center[1], 2.5F, 1.0e-4F);
        EXPECT_NEAR(center[2], 0.0F, 1.0e-4F);

        const auto [widthSpan, heightSpan] = visibleExtent(width, height);
        const auto expectedX = static_cast<short>((0.5F + 2.5F / widthSpan) * width);
        const auto expectedY = static_cast<short>((0.5F + 2.5F / heightSpan) * height);
        EXPECT_EQ(style.cursorPosition(), SbVec2s(expectedX, expectedY));
    }
}
}  // namespace

// SPDX-License-Identifier: LGPL-2.1-or-later

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <iterator>
#include <memory>
#include <string>
#include <vector>

#include <QApplication>
#include <QCoreApplication>
#include <QEvent>

#include <Inventor/SbRotation.h>
#include <Inventor/SbTime.h>
#include <Inventor/SbVec2s.h>
#include <Inventor/SbVec3f.h>
#include <Inventor/SbViewportRegion.h>
#include <Inventor/SoRenderManager.h>
#include <Inventor/events/SoLocation2Event.h>
#include <Inventor/events/SoMouseButtonEvent.h>
#include <Inventor/nodes/SoEventCallback.h>
#include <Inventor/nodes/SoOrthographicCamera.h>

#include <App/Application.h>
#include <App/Document.h>
#include <Gui/Application.h>
#include <Gui/Document.h>
#include <Gui/MainWindow.h>
#include <Gui/Navigation/NavigationStyle.h>
#include <Gui/View3DInventor.h>
#include <Gui/View3DInventorViewer.h>

#include "QtApplicationEnvironment.h"

namespace
{

struct RecordedEvent
{
    SoType type {SoType::badType()};
    SoMouseButtonEvent::Button button {SoMouseButtonEvent::ANY};
    SoButtonEvent::State state {SoButtonEvent::UNKNOWN};
    SbVec2s position {0, 0};
    SbTime time {SbTime::zero()};
};

class ExposedMayaGestureNavigationStyle: public Gui::MayaGestureNavigationStyle
{
public:
    using Gui::MayaGestureNavigationStyle::inGesture;
    using Gui::MayaGestureNavigationStyle::mousedownConsumedCount;
    using Gui::MayaGestureNavigationStyle::mousedownConsumedEvents;
    using Gui::MayaGestureNavigationStyle::mouseMoveThreshold;
    using Gui::MayaGestureNavigationStyle::processSoEvent;
    using Gui::MayaGestureNavigationStyle::thisClickIsComplex;
};

static_assert(sizeof(ExposedMayaGestureNavigationStyle) == sizeof(Gui::MayaGestureNavigationStyle));

SoMouseButtonEvent makeButtonEvent(
    SoMouseButtonEvent::Button button,
    SoButtonEvent::State state,
    SbVec2s position,
    double seconds
)
{
    SoMouseButtonEvent event;
    event.setButton(button);
    event.setState(state);
    event.setPosition(position);
    event.setTime(SbTime(seconds));
    return event;
}

class MayaGestureNavigationStyleTest: public ::testing::Test
{
protected:
    static void SetUpTestSuite()
    {
        if (qgetenv("QT_QPA_PLATFORM").isEmpty()) {
            qputenv("QT_QPA_PLATFORM", "offscreen");
        }
        Gui::Test::ensureGuiApplication();
    }

    static void recordEventCB(void* userdata, SoEventCallback* callback)
    {
        auto* log = static_cast<std::vector<RecordedEvent>*>(userdata);
        const SoEvent* event = callback->getEvent();
        if (!event) {
            return;
        }
        RecordedEvent entry;
        entry.type = event->getTypeId();
        entry.position = event->getPosition();
        entry.time = event->getTime();
        if (event->isOfType(SoMouseButtonEvent::getClassTypeId())) {
            const auto* mouseEvent = static_cast<const SoMouseButtonEvent*>(event);
            entry.button = mouseEvent->getButton();
            entry.state = mouseEvent->getState();
        }
        log->push_back(entry);
    }

    void SetUp() override
    {
        App::DocumentInitFlags flags;
        flags.createView = false;
        docName = App::GetApplication().getUniqueDocumentName("maya_gesture_test");
        auto* document = App::GetApplication().newDocument(docName.c_str(), "testUser", flags);
        ASSERT_NE(document, nullptr);

        auto* guiDocument = Gui::Application::Instance->getDocument(document);
        ASSERT_NE(guiDocument, nullptr);

        view = dynamic_cast<Gui::View3DInventor*>(
            guiDocument->createView(Gui::View3DInventor::getClassTypeId())
        );
        ASSERT_NE(view, nullptr);
        viewer = view->getViewer();
        ASSERT_NE(viewer, nullptr);

        viewer->setCameraType(SoOrthographicCamera::getClassTypeId());
        auto* camera = viewer->getCamera();
        ASSERT_NE(camera, nullptr);
        camera->position = SbVec3f(0.0F, 0.0F, 10.0F);
        camera->orientation = SbRotation::identity();
        camera->nearDistance = 1.0F;
        camera->farDistance = 100.0F;
        camera->focalDistance = 10.0F;
        viewer->getSoRenderManager()->setViewportRegion(SbViewportRegion(400, 400));

        viewer->addEventCallback(SoEvent::getClassTypeId(), &recordEventCB, &recordedEvents);
        QApplication::processEvents();
    }

    void TearDown() override
    {
        if (viewer) {
            viewer->removeEventCallback(SoEvent::getClassTypeId(), &recordEventCB, &recordedEvents);
        }
        if (App::GetApplication().getDocument(docName.c_str())) {
            EXPECT_TRUE(App::GetApplication().closeDocument(docName.c_str()));
        }
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        QApplication::processEvents();
    }

    std::string docName;
    Gui::View3DInventor* view {nullptr};
    Gui::View3DInventorViewer* viewer {nullptr};
    std::vector<RecordedEvent> recordedEvents;
};

}  // namespace

TEST_F(MayaGestureNavigationStyleTest, repeatedButton1PressesStayBoundedAndNormalClickReplaysOnce)
{
    auto style = std::make_unique<ExposedMayaGestureNavigationStyle>();
    style->setViewer(viewer);

    const int capacity = static_cast<int>(std::size(style->mousedownConsumedEvents));
    ASSERT_EQ(capacity, 5);

    // Normal press and release replays the single saved mouse-down event once.
    const SbVec2s clickPos(120, 140);
    const auto normalDown
        = makeButtonEvent(SoMouseButtonEvent::BUTTON1, SoButtonEvent::DOWN, clickPos, 1.0);
    const auto normalUp
        = makeButtonEvent(SoMouseButtonEvent::BUTTON1, SoButtonEvent::UP, clickPos, 1.1);

    EXPECT_TRUE(style->processSoEvent(&normalDown));
    EXPECT_EQ(style->mousedownConsumedCount, 1);
    EXPECT_TRUE(recordedEvents.empty());

    style->processSoEvent(&normalUp);
    EXPECT_EQ(style->mousedownConsumedCount, 0);
    ASSERT_EQ(recordedEvents.size(), 2U);
    EXPECT_EQ(recordedEvents[0].type, SoMouseButtonEvent::getClassTypeId());
    EXPECT_EQ(recordedEvents[0].button, SoMouseButtonEvent::BUTTON1);
    EXPECT_EQ(recordedEvents[0].state, SoButtonEvent::DOWN);
    EXPECT_EQ(recordedEvents[0].position, clickPos);
    EXPECT_DOUBLE_EQ(recordedEvents[0].time.getValue(), 1.0);
    EXPECT_EQ(recordedEvents[1].type, SoMouseButtonEvent::getClassTypeId());
    EXPECT_EQ(recordedEvents[1].button, SoMouseButtonEvent::BUTTON1);
    EXPECT_EQ(recordedEvents[1].state, SoButtonEvent::UP);
    EXPECT_EQ(recordedEvents[1].position, clickPos);

    // Repeated BUTTON1 presses without an intervening release must not assert
    // or write past mousedownConsumedEvents.
    recordedEvents.clear();
    const SbVec2s burstPos(100, 100);
    const int burstCount = capacity + 4;
    for (int i = 0; i < burstCount; ++i) {
        const auto press = makeButtonEvent(
            SoMouseButtonEvent::BUTTON1,
            SoButtonEvent::DOWN,
            burstPos,
            2.0 + static_cast<double>(i)
        );
        EXPECT_TRUE(style->processSoEvent(&press));
        EXPECT_EQ(style->mousedownConsumedCount, std::min(i + 1, capacity));
        EXPECT_FALSE(style->thisClickIsComplex);
        EXPECT_FALSE(style->inGesture);
        EXPECT_TRUE(recordedEvents.empty());
    }

    const auto burstRelease
        = makeButtonEvent(SoMouseButtonEvent::BUTTON1, SoButtonEvent::UP, burstPos, 20.0);
    style->processSoEvent(&burstRelease);
    EXPECT_EQ(style->mousedownConsumedCount, 0);
    ASSERT_EQ(recordedEvents.size(), static_cast<std::size_t>(capacity + 1));
    for (int i = 0; i < capacity; ++i) {
        EXPECT_EQ(recordedEvents[static_cast<std::size_t>(i)].button, SoMouseButtonEvent::BUTTON1);
        EXPECT_EQ(recordedEvents[static_cast<std::size_t>(i)].state, SoButtonEvent::DOWN);
        EXPECT_DOUBLE_EQ(
            recordedEvents[static_cast<std::size_t>(i)].time.getValue(),
            2.0 + static_cast<double>(i)
        );
    }
    EXPECT_EQ(recordedEvents[static_cast<std::size_t>(capacity)].button, SoMouseButtonEvent::BUTTON1);
    EXPECT_EQ(recordedEvents[static_cast<std::size_t>(capacity)].state, SoButtonEvent::UP);

    // Subsequent normal press and release still replays the saved event once.
    recordedEvents.clear();
    const SbVec2s afterPos(150, 160);
    const auto afterDown
        = makeButtonEvent(SoMouseButtonEvent::BUTTON1, SoButtonEvent::DOWN, afterPos, 30.0);
    const auto afterUp
        = makeButtonEvent(SoMouseButtonEvent::BUTTON1, SoButtonEvent::UP, afterPos, 30.1);
    EXPECT_TRUE(style->processSoEvent(&afterDown));
    EXPECT_EQ(style->mousedownConsumedCount, 1);
    EXPECT_TRUE(recordedEvents.empty());

    style->processSoEvent(&afterUp);
    EXPECT_EQ(style->mousedownConsumedCount, 0);
    ASSERT_EQ(recordedEvents.size(), 2U);
    EXPECT_EQ(recordedEvents[0].button, SoMouseButtonEvent::BUTTON1);
    EXPECT_EQ(recordedEvents[0].state, SoButtonEvent::DOWN);
    EXPECT_EQ(recordedEvents[0].position, afterPos);
    EXPECT_EQ(recordedEvents[1].button, SoMouseButtonEvent::BUTTON1);
    EXPECT_EQ(recordedEvents[1].state, SoButtonEvent::UP);
    EXPECT_EQ(recordedEvents[1].position, afterPos);
}

TEST_F(MayaGestureNavigationStyleTest, repeatedButton2PressesStayBoundedAcrossDragReplay)
{
    auto style = std::make_unique<ExposedMayaGestureNavigationStyle>();
    style->setViewer(viewer);
    style->setPopupMenuEnabled(false);

    const int capacity = static_cast<int>(std::size(style->mousedownConsumedEvents));
    ASSERT_EQ(capacity, 5);

    const SbVec2s startPos(100, 100);
    const int burstCount = capacity + 3;
    for (int i = 0; i < burstCount; ++i) {
        const auto press = makeButtonEvent(
            SoMouseButtonEvent::BUTTON2,
            SoButtonEvent::DOWN,
            startPos,
            10.0 + static_cast<double>(i)
        );
        EXPECT_TRUE(style->processSoEvent(&press));
        EXPECT_EQ(style->mousedownConsumedCount, std::min(i + 1, capacity));
        EXPECT_FALSE(style->thisClickIsComplex);
        EXPECT_FALSE(style->inGesture);
        EXPECT_TRUE(recordedEvents.empty());
    }

    // Breaking the move threshold without Alt replays the saved events and forwards the move.
    const SbVec2s movedPos(
        static_cast<short>(startPos[0] + style->mouseMoveThreshold + 10),
        startPos[1]
    );
    SoLocation2Event moveEvent;
    moveEvent.setPosition(movedPos);
    moveEvent.setTime(SbTime(25.0));

    style->processSoEvent(&moveEvent);
    EXPECT_EQ(style->mousedownConsumedCount, 0);
    ASSERT_EQ(recordedEvents.size(), static_cast<std::size_t>(capacity + 1));
    for (int i = 0; i < capacity; ++i) {
        EXPECT_EQ(recordedEvents[static_cast<std::size_t>(i)].button, SoMouseButtonEvent::BUTTON2);
        EXPECT_EQ(recordedEvents[static_cast<std::size_t>(i)].state, SoButtonEvent::DOWN);
        EXPECT_DOUBLE_EQ(
            recordedEvents[static_cast<std::size_t>(i)].time.getValue(),
            10.0 + static_cast<double>(i)
        );
    }
    EXPECT_EQ(
        recordedEvents[static_cast<std::size_t>(capacity)].type,
        SoLocation2Event::getClassTypeId()
    );
    EXPECT_EQ(recordedEvents[static_cast<std::size_t>(capacity)].position, movedPos);

    const auto release
        = makeButtonEvent(SoMouseButtonEvent::BUTTON2, SoButtonEvent::UP, movedPos, 26.0);
    style->processSoEvent(&release);
    EXPECT_EQ(style->mousedownConsumedCount, 0);
}

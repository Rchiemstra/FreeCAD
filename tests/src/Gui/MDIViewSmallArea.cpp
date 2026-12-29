// SPDX-License-Identifier: LGPL-2.1-or-later

#include <gtest/gtest.h>

#include <string>

#include <QAbstractButton>
#include <QApplication>
#include <QCoreApplication>
#include <QEvent>
#include <QLabel>
#include <QMdiArea>
#include <QMdiSubWindow>
#include <QPoint>
#include <QRect>
#include <QScopeGuard>
#include <QSize>
#include <QSlider>
#include <QString>
#include <QWidget>

#include <App/Application.h>
#include <App/Document.h>
#include <Gui/Application.h>
#include <Gui/Document.h>
#include <Gui/MDIView.h>
#include <Gui/MainWindow.h>
#include <Gui/SplitView3DInventor.h>
#include <src/App/InitApplication.h>

#ifdef FREECAD_TEST_CAM_SIMULATOR
#include <Mod/CAM/PathSimulator/AppGL/GuiDisplay.h>
#include <Mod/CAM/PathSimulator/AppGL/ViewCAMSimulator.h>
#endif

namespace
{

class MDIViewSmallArea: public ::testing::Test
{
protected:
    static void SetUpTestSuite()
    {
        if (qgetenv("QT_QPA_PLATFORM").isEmpty()) {
            qputenv("QT_QPA_PLATFORM", "offscreen");
        }
        if (!QApplication::instance()) {
            static int argc = 1;
            static char executable[] = "MDIViewSmallArea";
            static char* argv[] = {executable, nullptr};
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
#ifdef FREECAD_TEST_CAM_SIMULATOR
        if (CAMSimulator::ViewCAMSimulator::getClassTypeId().isBad()) {
            CAMSimulator::ViewCAMSimulator::init();
        }
#endif
    }

    void SetUp() override
    {
        App::DocumentInitFlags flags;
        flags.createView = false;
        name = App::GetApplication().getUniqueDocumentName("MDIViewSmallArea");
        auto* document = App::GetApplication().newDocument(name.c_str(), "viewSize", flags);
        guiDocument = Gui::Application::Instance->getDocument(document);
        ASSERT_NE(guiDocument, nullptr);
    }

    void TearDown() override
    {
        EXPECT_TRUE(App::GetApplication().closeDocument(name.c_str()));
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        QApplication::processEvents();
    }

    static void expectTracksTabbedMdiArea(QWidget* view)
    {
        expectTracksTabbedMdiArea(view, [] {});
    }

    template<typename CheckSmall>
    static void expectTracksTabbedMdiArea(QWidget* view, CheckSmall&& checkSmall)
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
            if (size == QSize(320, 180)) {
                checkSmall();
            }
        }
    }

    Gui::Document* guiDocument {nullptr};
    std::string name;
};

TEST_F(MDIViewSmallArea, splitViewTracksSmallTabbedMdiArea)
{
    auto* view = new Gui::SplitView3DInventor(2, guiDocument, nullptr);
    Gui::getMainWindow()->addWindow(view);

    expectTracksTabbedMdiArea(view);
}

#ifdef FREECAD_TEST_CAM_SIMULATOR
TEST_F(MDIViewSmallArea, camSimulatorTracksSmallTabbedMdiAreaWithUsableControls)
{
    auto* view = new CAMSimulator::ViewCAMSimulator(guiDocument, nullptr);
    Gui::getMainWindow()->addWindow(view);
    auto* panel = view->findChild<CAMSimulator::GuiDisplay*>();
    ASSERT_NE(panel, nullptr);

    expectTracksTabbedMdiArea(view, [&] {
        const QRect panelInView(panel->mapTo(view, QPoint(0, 0)), panel->size());
        EXPECT_TRUE(view->rect().contains(panelInView));
        auto* fps = panel->findChild<QLabel*>(QStringLiteral("fpsLabel"));
        ASSERT_NE(fps, nullptr);
        EXPECT_TRUE(fps->isHidden());
        panel->setFps(60, true);
        QApplication::processEvents();
        int buttons = 0;
        int sliders = 0;
        for (auto* control : panel->findChildren<QWidget*>(QString(), Qt::FindDirectChildrenOnly)) {
            SCOPED_TRACE(control->objectName().toStdString());
            EXPECT_TRUE(control->isVisible());
            const QRect inView(control->mapTo(view, QPoint(0, 0)), control->size());
            EXPECT_TRUE(view->rect().contains(inView));
            if (qobject_cast<QAbstractButton*>(control)) {
                ++buttons;
            }
            else if (qobject_cast<QSlider*>(control)) {
                ++sliders;
            }
        }
        EXPECT_EQ(buttons, 12);
        panel->setFps(0, false);
        EXPECT_TRUE(fps->isHidden());
        EXPECT_EQ(sliders, 1);
    });
}
#endif

}  // namespace

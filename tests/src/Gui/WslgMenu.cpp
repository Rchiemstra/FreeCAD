// SPDX-License-Identifier: LGPL-2.1-or-later

#include <gtest/gtest.h>

#include <QApplication>
#include <QFile>
#include <QLibrary>
#include <QMenu>
#include <QMenuBar>
#include <QProcess>
#include <QSignalSpy>
#include <QStandardPaths>
#include <QWindow>
#include <QtTest/QTest>

#include <Gui/FreeCADStyle.h>
#include <Gui/ViewDropDocking.h>
#include <Gui/WslgMenu.h>
#include <src/TimeScale.h>

namespace
{

class WslgMenuTest: public ::testing::Test
{
protected:
    static void SetUpTestSuite()
    {
        if (!qEnvironmentVariableIsSet("FC_MENU_X11_CHILD")) {
            qputenv("QT_QPA_PLATFORM", "offscreen");
        }
        static int argc = 1;
        static char executable[] = "ViewDropDocking_tests_run";
        static char* argv[] = {executable, nullptr};
        if (!QApplication::instance()) {
            new QApplication(argc, argv);
        }
    }

    void SetUp() override
    {
        qApp->installEventFilter(&filter);
        file->addAction(QStringLiteral("New document"));
        edit->addAction(QStringLiteral("Undo"));
        owner.setGeometry(50, 50, 600, 400);
        bar.resize(600, bar.sizeHint().height());
        owner.show();
        QApplication::processEvents();
    }

    QList<QWindow*> parents;
    int syncCount = 0;
    bool canReparent = true;
    Gui::WslgMenuEventFilter filter {
        nullptr,
        [this](QWindow* popup, QWindow* parent) {
            EXPECT_EQ(popup->isVisible(), parent != nullptr);
            parents.append(parent);
            return canReparent;
        },
        [this] {
            EXPECT_TRUE(fallback->isVisible());
            EXPECT_EQ(fallback->windowHandle()->size(), QSize(1, 1));
            ++syncCount;
        }
    };
    QWidget owner;
    QMenuBar bar {&owner};
    QMenu* file = bar.addMenu(QStringLiteral("File"));
    QMenu* edit = bar.addMenu(QStringLiteral("Edit"));
    QMenu* fallback = file;
};

TEST_F(WslgMenuTest, usesOffscreenPlatform)
{
    EXPECT_EQ(QGuiApplication::platformName(), QLatin1String("offscreen"));
}

TEST_F(WslgMenuTest, shorterHoverDelayOnlyAppliesToMenuBarDropdownsOnWslg)
{
    Gui::FreeCADStyle wslg(true);
    Gui::FreeCADStyle regular;
    QMenu context;
    auto* nested = file->addMenu(QStringLiteral("More"));
    constexpr auto delay = QStyle::SH_Menu_SubMenuPopupDelay;
    EXPECT_EQ(wslg.styleHint(delay, nullptr, file), 100);
    EXPECT_EQ(regular.styleHint(delay, nullptr, file),
              regular.baseStyle()->styleHint(delay, nullptr, file));
    const QList<QMenu*> otherMenus {&context, nested, nullptr};
    for (auto* menu : otherMenus) {
        EXPECT_EQ(wslg.styleHint(delay, nullptr, menu),
                  wslg.baseStyle()->styleHint(delay, nullptr, menu));
    }
    constexpr auto other = QStyle::SH_Menu_Scrollable;
    EXPECT_EQ(wslg.styleHint(other, nullptr, file),
              wslg.baseStyle()->styleHint(other, nullptr, file));
}

TEST_F(WslgMenuTest, rapidSweepReleasesEachDropdownBeforeMappingTheNext)
{
    bar.setActiveAction(file->menuAction());
    ASSERT_TRUE(file->isVisible());
    auto* host = owner.windowHandle();
    ASSERT_NE(host, nullptr);
    EXPECT_EQ(parents, QList<QWindow*> {host});
    const auto pos = bar.actionGeometry(edit->menuAction()).center();
    QMouseEvent move(QEvent::MouseMove, pos, bar.mapToGlobal(pos),
                     Qt::NoButton, Qt::NoButton, Qt::NoModifier);
    QApplication::sendEvent(&bar, &move);
    EXPECT_FALSE(file->isVisible());
    ASSERT_TRUE(edit->isVisible());
    QTest::keyClick(edit, Qt::Key_Escape);
    EXPECT_FALSE(edit->isVisible());
    EXPECT_EQ(parents, (QList<QWindow*> {host, nullptr, host, nullptr}));
    EXPECT_EQ(syncCount, 0);
}

TEST_F(WslgMenuTest, switchingSubmenusKeepsTheWholeChainOnTheOwner)
{
    // Toolbars and Panels use QAction::setMenu with a parentless QMenu.
    QMenu toolbars;
    auto* action = file->addAction(QStringLiteral("Toolbars"));
    action->setMenu(&toolbars);
    auto* nested = toolbars.addMenu(QStringLiteral("More"));
    nested->addAction(QStringLiteral("Item"));
    auto* sibling = file->addMenu(QStringLiteral("Workbench"));
    sibling->addAction(QStringLiteral("Part"));
    auto* host = owner.windowHandle();

    bar.setActiveAction(file->menuAction());
    file->setActiveAction(action);
    QTest::keyClick(file, Qt::Key_Right);
    ASSERT_TRUE(toolbars.isVisible());
    toolbars.setActiveAction(nested->menuAction());
    QTest::keyClick(&toolbars, Qt::Key_Right);
    ASSERT_TRUE(nested->isVisible());
    EXPECT_EQ(parents, (QList<QWindow*> {host, host, host}));

    file->setActiveAction(sibling->menuAction());
    QTest::keyClick(file, Qt::Key_Right);
    ASSERT_TRUE(sibling->isVisible());
    EXPECT_FALSE(toolbars.isVisible());
    EXPECT_FALSE(nested->isVisible());
    EXPECT_EQ(parents, (QList<QWindow*> {host, host, host, nullptr, nullptr, host}));
    QTest::keyClick(sibling, Qt::Key_Escape);
    EXPECT_TRUE(file->isVisible());
    QTest::keyClick(file, Qt::Key_Escape);
    EXPECT_EQ(parents.count(nullptr), 4);
    EXPECT_EQ(syncCount, 0);
}

TEST_F(WslgMenuTest, oversizedSubmenuFallsBackWithoutReleasingItsParent)
{
    auto* submenu = file->addMenu(QStringLiteral("Large"));
    fallback = submenu;
    submenu->addAction(QStringLiteral("First item"));
    submenu->addAction(QStringLiteral("Second item"));
    submenu->setMinimumWidth(owner.width() + 1);
    bar.setActiveAction(file->menuAction());
    file->setActiveAction(submenu->menuAction());
    QTest::keyClick(file, Qt::Key_Right);
    ASSERT_TRUE(submenu->isVisible());
    QApplication::processEvents();
    const QSize size = submenu->size();
    ASSERT_GT(size.width(), owner.width());
    QTest::keyClick(submenu, Qt::Key_Escape);
    EXPECT_EQ(syncCount, 1);
    EXPECT_EQ(submenu->windowHandle()->size(), size);
    EXPECT_EQ(parents, QList<QWindow*> {owner.windowHandle()});
    file->hide();
    EXPECT_EQ(parents, (QList<QWindow*> {owner.windowHandle(), nullptr}));
}

TEST_F(WslgMenuTest, openingAContextMenuDoesNotDisplaceTheEmbeddedSubmenu)
{
    QMenu context;
    auto* submenu = context.addMenu(QStringLiteral("Context submenu"));
    submenu->addAction(QStringLiteral("Item"));
    auto* recent = file->addMenu(QStringLiteral("Recent"));
    recent->addAction(QStringLiteral("Document"));
    bar.setActiveAction(file->menuAction());
    file->setActiveAction(recent->menuAction());
    QTest::keyClick(file, Qt::Key_Right);
    ASSERT_TRUE(recent->isVisible());
    recent->setActiveAction(recent->actions().first());
    context.popup(QPoint(250, 150));
    context.setActiveAction(submenu->menuAction());
    QTest::keyClick(&context, Qt::Key_Right);
    ASSERT_TRUE(submenu->isVisible());
    context.hide();
    EXPECT_TRUE(recent->isVisible());
    const auto host = owner.windowHandle();
    EXPECT_EQ(parents, (QList<QWindow*> {host, host, host, host, nullptr, nullptr}));
    EXPECT_EQ(syncCount, 0);
    file->hide();
    EXPECT_EQ(parents.count(nullptr), 4);
}

TEST_F(WslgMenuTest, contextMenuAndSubmenuEmbedOnTheOwnerWindow)
{
    QMenu context;
    auto* submenu = context.addMenu(QStringLiteral("More"));
    submenu->addAction(QStringLiteral("Item"));
    const auto host = owner.windowHandle();

    context.popup(QPoint(100, 100));
    ASSERT_TRUE(context.isVisible());
    EXPECT_EQ(parents, QList<QWindow*> {host});
    context.setActiveAction(submenu->menuAction());
    QTest::keyClick(&context, Qt::Key_Right);
    ASSERT_TRUE(submenu->isVisible());
    EXPECT_EQ(parents, (QList<QWindow*> {host, host}));
    QTest::keyClick(submenu, Qt::Key_Escape);
    EXPECT_FALSE(submenu->isVisible());
    EXPECT_EQ(parents, (QList<QWindow*> {host, host, nullptr}));
    context.hide();
    EXPECT_EQ(parents, (QList<QWindow*> {host, host, nullptr, nullptr}));
    EXPECT_EQ(syncCount, 0);
}

TEST_F(WslgMenuTest, parentedContextMenuEmbedsIntoItsWidgetWindow)
{
    QMenu context(&owner);
    context.addAction(QStringLiteral("Item"));
    const auto host = owner.windowHandle();

    context.popup(QPoint(100, 100));
    ASSERT_TRUE(context.isVisible());
    EXPECT_EQ(parents, QList<QWindow*> {host});
    context.hide();
    EXPECT_EQ(parents, (QList<QWindow*> {host, nullptr}));
    EXPECT_EQ(syncCount, 0);
}

TEST_F(WslgMenuTest, parentedContextMenuUsesTheActiveWindow)
{
    QWidget other;
    other.setGeometry(300, 50, 600, 400);
    other.show();
    QSignalSpy activated(other.windowHandle(), &QWindow::activeChanged);
    other.activateWindow();
    if (!other.isActiveWindow()) {
        ASSERT_TRUE(activated.wait(1000));
    }
    ASSERT_TRUE(other.isActiveWindow());
    ASSERT_EQ(QApplication::activeWindow(), &other);

    QMenu context(&owner);
    context.addAction(QStringLiteral("Item"));
    const auto host = other.windowHandle();

    context.popup(QPoint(350, 150));
    ASSERT_TRUE(context.isVisible());
    EXPECT_EQ(parents, QList<QWindow*> {host});
    context.hide();
    EXPECT_EQ(parents, (QList<QWindow*> {host, nullptr}));
    EXPECT_EQ(syncCount, 0);
}

TEST_F(WslgMenuTest, menuParentedToAMenuFallsBackToTheActiveWindow)
{
    QMenu parent;
    auto* child = parent.addMenu(QStringLiteral("Child"));
    child->addAction(QStringLiteral("Item"));
    const auto host = owner.windowHandle();

    child->popup(QPoint(100, 100));
    ASSERT_TRUE(child->isVisible());
    EXPECT_EQ(parents, QList<QWindow*> {host});
    child->hide();
    EXPECT_EQ(parents, (QList<QWindow*> {host, nullptr}));
    EXPECT_EQ(syncCount, 0);
}

TEST_F(WslgMenuTest, oversizedContextMenuMinimizesOnHide)
{
    QMenu context(&owner);
    context.addAction(QStringLiteral("Item"));
    context.setMinimumWidth(owner.width() + 1);
    fallback = &context;

    context.popup(QPoint(100, 100));
    ASSERT_TRUE(context.isVisible());
    QApplication::processEvents();
    const QSize size = context.size();
    ASSERT_GT(size.width(), owner.width());
    context.hide();
    EXPECT_EQ(syncCount, 1);
    EXPECT_EQ(context.windowHandle()->size(), size);
    EXPECT_TRUE(parents.isEmpty());
}

TEST_F(WslgMenuTest, oversizedMenuStaysTopLevelAndRecoversItsSizeOnEveryClose)
{
    owner.resize(600, bar.height() + 5);
    for (int pass = 1; pass <= 3; ++pass) {
        bar.setActiveAction(file->menuAction());
        QApplication::processEvents();
        ASSERT_TRUE(file->isVisible());
        const QSize size = file->size();
        ASSERT_GT(size.height(), 5);
        ASSERT_EQ(file->windowHandle()->size(), size);
        EXPECT_EQ(syncCount, pass - 1);
        file->hide();
        EXPECT_EQ(syncCount, pass);
        EXPECT_EQ(file->size(), size);
        EXPECT_EQ(file->windowHandle()->size(), size);
        file->addAction(QStringLiteral("Another action"));
    }
    EXPECT_TRUE(parents.isEmpty());
}

TEST_F(WslgMenuTest, ignoresOtherPopupsAndNonPopupMenus)
{
    QWidget popup(nullptr, Qt::Popup);
    popup.show();
    popup.hide();
    QMenu menu;
    menu.addAction(QStringLiteral("Item"));
    menu.setWindowFlags(Qt::Tool);
    menu.show();
    menu.hide();
    EXPECT_EQ(syncCount, 0);
    EXPECT_TRUE(parents.isEmpty());
}

TEST_F(WslgMenuTest, fallbackAfterFailedReparentDoesNotBlockNextMenu)
{
    canReparent = false;
    bar.setActiveAction(file->menuAction());
    ASSERT_TRUE(file->isVisible());
    file->hide();
    EXPECT_EQ(syncCount, 1);
    EXPECT_EQ(file->windowHandle()->size(), file->size());
    canReparent = true;
    bar.setActiveAction(edit->menuAction());
    edit->hide();
    EXPECT_EQ(parents, (QList<QWindow*> {owner.windowHandle(), owner.windowHandle(), nullptr}));
    EXPECT_EQ(syncCount, 1);
}

TEST_F(WslgMenuTest, neverEmbedsIntoAHiddenOwner)
{
    QWidget hidden;
    QMenuBar hiddenBar(&hidden);
    file->setParent(&hiddenBar, Qt::Popup);
    file->popup(QPoint(50, 50));
    ASSERT_TRUE(file->isVisible());
    file->hide();
    EXPECT_EQ(syncCount, 1);
    EXPECT_TRUE(parents.isEmpty());
}

TEST_F(WslgMenuTest, secondPopupDoesNotDisplaceAnEmbeddedMenu)
{
    const auto pt = bar.mapToGlobal(QPoint(0, bar.height()));
    edit->popup(pt);
    file->popup(pt);
    ASSERT_TRUE(edit->isVisible());
    ASSERT_TRUE(file->isVisible());
    file->hide();
    EXPECT_EQ(syncCount, 1);
    edit->hide();
    EXPECT_EQ(parents, (QList<QWindow*> {owner.windowHandle(), nullptr}));
}

TEST_F(WslgMenuTest, ignoresHideWithoutAMatchingShow)
{
    // A widget can receive a hide event without having a native popup,
    // or after a window was shown before the filter was installed.
    QHideEvent hide;
    QApplication::sendEvent(file, &hide);
    qApp->removeEventFilter(&filter);
    bar.setActiveAction(file->menuAction());
    ASSERT_TRUE(file->isVisible());
    const auto size = file->size();
    qApp->installEventFilter(&filter);
    file->hide();
    EXPECT_EQ(file->windowHandle()->size(), size);
    EXPECT_EQ(syncCount, 0);
    EXPECT_TRUE(parents.isEmpty());
}

#if defined(Q_OS_LINUX) && QT_CONFIG(xcb)
TEST_F(WslgMenuTest, doesNotInstallNativeFilterOnOffscreenPlatform)
{
    ASSERT_EQ(QGuiApplication::platformName(), QLatin1String("offscreen"));
    const auto count = qApp->children().size();
    EXPECT_FALSE(Gui::WslgMenuEventFilter::install(qApp, true));
    EXPECT_EQ(qApp->children().size(), count);
}

TEST_F(WslgMenuTest, nativeParentChangesOnlyWhileDropdownFits)
{
    // The rest of this test binary depends on offscreen window geometry.
    // Exercise the real X11 calls in a separate process with its own display.
    if (!qEnvironmentVariableIsSet("FC_MENU_X11_CHILD")) {
        const auto xvfb = QStandardPaths::findExecutable(QStringLiteral("xvfb-run"));
        if (xvfb.isEmpty()) {
            GTEST_SKIP() << "xvfb-run is unavailable";
        }
        QProcess child;
        auto env = QProcessEnvironment::systemEnvironment();
        env.insert(QStringLiteral("QT_QPA_PLATFORM"), QStringLiteral("xcb"));
        env.insert(QStringLiteral("FC_MENU_X11_CHILD"), QStringLiteral("1"));
        env.remove(QStringLiteral("GTEST_OUTPUT"));
        env.remove(QStringLiteral("GTEST_TOTAL_SHARDS"));
        env.remove(QStringLiteral("GTEST_SHARD_INDEX"));
        child.setProcessEnvironment(env);
        child.start(
            xvfb,
            {QStringLiteral("-a"), QFile::symLinkTarget(QStringLiteral("/proc/self/exe")),
             QStringLiteral("--gtest_filter=WslgMenuTest.nativeParentChangesOnlyWhileDropdownFits"),
             QStringLiteral("--gtest_repeat=1")}
        );
        ASSERT_TRUE(child.waitForFinished(
            static_cast<int>(tests::scaledTimeout(std::chrono::seconds(30)).count())))
            << child.errorString().toStdString();
        const auto log = child.readAllStandardOutput() + child.readAllStandardError();
        ASSERT_EQ(child.exitStatus(), QProcess::NormalExit) << log.toStdString();
        ASSERT_EQ(child.exitCode(), 0) << log.toStdString();
        EXPECT_TRUE(log.contains("[  PASSED  ] 1 test.")) << log.toStdString();
        return;
    }

    ASSERT_EQ(QGuiApplication::platformName(), QLatin1String("xcb"));
    qApp->removeEventFilter(&filter);
    auto* native = qApp->nativeInterface<QNativeInterface::QX11Application>();
    ASSERT_NE(native, nullptr);
    auto* display = native->display();
    auto& x11 = Gui::ViewDropDockingInternal::x11Pointer();
    ASSERT_TRUE(x11.queryTree && x11.rootWindow && x11.freeMemory);
    const auto parentOf = [&](QMenu* menu) {
        unsigned long root = 0, parent = 0, *children = nullptr;
        unsigned int count = 0;
        EXPECT_TRUE(x11.queryTree(display, menu->winId(), &root, &parent, &children, &count));
        if (children) {
            x11.freeMemory(children);
        }
        return parent;
    };
    // A regular X server or an incomplete Xlib must leave Qt in control.
    const auto countBefore = qApp->children().size();
    EXPECT_FALSE(Gui::WslgMenuEventFilter::install(qApp, false));
    static QByteArray missing;
    for (const char* symbol : {"XDefaultRootWindow", "XTranslateCoordinates",
                               "XReparentWindow", "XSync"}) {
        missing = symbol;
        const auto resolve = [](const char* name) -> QFunctionPointer {
            return missing == name ? nullptr : QLibrary::resolve(QStringLiteral("X11"), 6, name);
        };
        EXPECT_FALSE(Gui::WslgMenuEventFilter::install(qApp, true, resolve)) << symbol;
    }
    EXPECT_EQ(qApp->children().size(), countBefore);
    ASSERT_TRUE(Gui::WslgMenuEventFilter::install(qApp, true));
    QMenu panels;
    panels.addAction(QStringLiteral("Model"));
    auto* action = file->addAction(QStringLiteral("Panels"));
    action->setMenu(&panels);
    // A repeated run can start with the X11 pointer already on the target.
    QTest::mouseMove(&bar, bar.actionGeometry(file->menuAction()).center());
    bar.setActiveAction(file->menuAction());
    ASSERT_TRUE(file->isVisible());
    EXPECT_EQ(parentOf(file), owner.winId());
    file->setActiveAction(action);
    QTest::keyClick(file, Qt::Key_Right);
    ASSERT_TRUE(panels.isVisible());
    EXPECT_EQ(parentOf(&panels), owner.winId());
    QTest::keyClick(&panels, Qt::Key_Escape);
    EXPECT_EQ(parentOf(&panels), x11.rootWindow(display));
    EXPECT_EQ(parentOf(file), owner.winId());
    QTest::keyClick(file, Qt::Key_Escape);
    EXPECT_EQ(parentOf(file), x11.rootWindow(display));

    QSignalSpy activated(owner.windowHandle(), &QWindow::activeChanged);
    owner.activateWindow();
    if (!owner.isActiveWindow()) {
        ASSERT_TRUE(activated.wait(
            static_cast<int>(tests::scaledTimeout(std::chrono::seconds(5)).count())));
    }
    ASSERT_TRUE(owner.isActiveWindow());
    QMenu context;
    context.addAction(QStringLiteral("Context item"));
    context.popup(QPoint(100, 100));
    ASSERT_TRUE(context.isVisible());
    EXPECT_EQ(parentOf(&context), owner.winId());
    context.hide();
    EXPECT_EQ(parentOf(&context), x11.rootWindow(display));

    owner.resize(600, bar.height() + 5);
    bar.setActiveAction(file->menuAction());
    ASSERT_TRUE(file->isVisible());
    EXPECT_EQ(parentOf(file), x11.rootWindow(display));
    file->hide();
    EXPECT_EQ(file->windowHandle()->size(), file->size());
}
#endif

}  // namespace

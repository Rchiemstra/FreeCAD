// SPDX-License-Identifier: LGPL-2.1-or-later

#include <gtest/gtest.h>

#include <App/Application.h>
#include <Base/Console.h>
#include <Base/Parameter.h>
#include <Gui/Application.h>
#include <Gui/MainWindow.h>
#include <src/App/InitApplication.h>
#include <src/TimeScale.h>

#include <QAbstractItemModel>
#include <QApplication>
#include <QDockWidget>
#include <QElapsedTimer>
#include <QEvent>
#include <QEventLoop>
#include <QLabel>
#include <QMenu>
#include <QMouseEvent>
#include <QTimer>
#include <QTreeWidget>
#include <QScopeGuard>
#include <QStatusBar>
#include <QWidget>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <thread>

namespace
{

// A deadlocked GUI thread cannot fail an assertion, so end the process if the
// guarded block does not return in time.
class DeadlockWatchdog
{
public:
    explicit DeadlockWatchdog(std::chrono::seconds limit)
        : thread([this, limit] {
            std::unique_lock<std::mutex> lock(mutex);
            if (!finished.wait_for(lock, limit, [this] { return done; })) {
                std::fputs(
                    "NotificationAreaReentrancy: the GUI thread did not return, "
                    "the notification area deadlocked\n",
                    stderr
                );
                std::fflush(stderr);
                std::_Exit(EXIT_FAILURE);
            }
        })
    {}

    ~DeadlockWatchdog()
    {
        {
            std::lock_guard<std::mutex> lock(mutex);
            done = true;
        }
        finished.notify_one();
        thread.join();
    }

    DeadlockWatchdog(const DeadlockWatchdog&) = delete;
    DeadlockWatchdog(DeadlockWatchdog&&) = delete;
    DeadlockWatchdog& operator=(const DeadlockWatchdog&) = delete;
    DeadlockWatchdog& operator=(DeadlockWatchdog&&) = delete;

private:
    std::mutex mutex;
    std::condition_variable finished;
    bool done = false;
    std::thread thread;
};

// Raises one console warning from the Show event of the notification popup,
// that is from inside NotificationBox::showText(). On platforms without
// raise() support (offscreen, minimal) Qt itself warns at this point.
class WarnWhileNotificationShows: public QObject
{
public:
    bool eventFilter(QObject* watched, QEvent* event) override
    {
        if (!warned && event->type() == QEvent::Show && watched->inherits("Gui::NotificationLabel")) {
            warned = true;
            Base::Console().warning(
                "NotificationAreaReentrancy: warning raised while a notification shows\n"
            );
        }
        return QObject::eventFilter(watched, event);
    }

    bool warned = false;
};

bool hasNotificationPopup()
{
    const auto widgets = QApplication::topLevelWidgets();
    return std::any_of(widgets.begin(), widgets.end(), [](const QWidget* widget) {
        return widget->inherits("Gui::NotificationLabel");
    });
}

// Waits until no notification popup is left. Hiding a popup by hand is not
// enough: it keeps its expire timer and deletes itself later, inside another
// test. The quiet period also covers a batch the area has not shown yet.
bool waitForNotificationPopupsToClose(int milliseconds)
{
    QElapsedTimer elapsed;
    elapsed.start();
    QElapsedTimer quiet;
    quiet.start();
    while (elapsed.elapsed() < milliseconds) {
        QApplication::processEvents(QEventLoop::AllEvents, 50);
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        if (hasNotificationPopup()) {
            quiet.restart();
        }
        else if (quiet.elapsed() >= 500) {
            return true;
        }
    }
    return false;
}

bool hasNotificationArea(const Gui::MainWindow* mainWindow)
{
    // NotificationArea has no Q_OBJECT; MainWindow registers it under this name.
    return mainWindow->statusBar()->findChild<QWidget*>(QStringLiteral("notificationArea"))
        != nullptr;
}

void processEventsFor(int milliseconds, const bool* stopWhenTrue = nullptr)
{
    QElapsedTimer elapsed;
    elapsed.start();
    while (elapsed.elapsed() < milliseconds && !(stopWhenTrue && *stopWhenTrue)) {
        QApplication::processEvents(QEventLoop::AllEvents, 50);
    }
}

class NotificationAreaReentrancyTest: public ::testing::Test
{
protected:
    static void SetUpTestSuite()
    {
        if (!QApplication::instance()) {
            static int argc = 1;
            static char name[] = "NotificationAreaReentrancy";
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
        preferences = App::GetApplication().GetParameterGroupByPath(
            "User parameter:BaseApp/Preferences/NotificationArea"
        );
        nonIntrusiveWasEnabled = preferences->GetBool("NonIntrusiveNotificationsEnabled", true);
        preventWasEnabled
            = preferences->GetBool("PreventNonIntrusiveNotificationsWhenWindowNotActive", true);
        preferences->SetBool("NonIntrusiveNotificationsEnabled", true);
        // No window is active under xvfb or offscreen; show the popup anyway.
        preferences->SetBool("PreventNonIntrusiveNotificationsWhenWindowNotActive", false);
        // Popups of this test close on their own after one second.
        notificationTime = preferences->GetInt("NotificationTime", 20);
        preferences->SetInt("NotificationTime", 1);
        // A popup left visible would be reused without a new Show event. One
        // shown before this test may last the default 20 seconds.
        ASSERT_TRUE(waitForNotificationPopupsToClose(25000));
    }

    void TearDown() override
    {
        EXPECT_TRUE(waitForNotificationPopupsToClose(5000))
            << "a notification popup outlived the test";
        preferences->SetInt("NotificationTime", notificationTime);
        preferences->SetBool("PreventNonIntrusiveNotificationsWhenWindowNotActive", preventWasEnabled);
        preferences->SetBool("NonIntrusiveNotificationsEnabled", nonIntrusiveWasEnabled);
    }

    ParameterGrp::handle preferences;
    bool nonIntrusiveWasEnabled = true;
    bool preventWasEnabled = true;
    long notificationTime = 20;
};

}  // namespace

TEST_F(NotificationAreaReentrancyTest, deleteAllBeforeExpiryKeepsLaterNotificationAlive)
{
    auto* mainWindow = Gui::MainWindow::getInstance();
    ASSERT_NE(mainWindow, nullptr);
    auto* area = mainWindow->statusBar()->findChild<QWidget*>(QStringLiteral("notificationArea"));
    auto* panel = mainWindow->findChild<QWidget*>(QStringLiteral("Notifications"));
    auto* observer = Base::Console().get("NotificationAreaObserver");
    ASSERT_NE(area, nullptr);
    ASSERT_NE(panel, nullptr);
    ASSERT_NE(observer, nullptr);
    auto* tree = panel->findChild<QTreeWidget*>();
    ASSERT_NE(tree, nullptr);
    auto* dock = qobject_cast<QDockWidget*>(panel->parentWidget());
    QWidget* shown = dock ? static_cast<QWidget*>(dock) : panel;
    const bool mainWasVisible = mainWindow->isVisible();
    const bool shownWasHidden = shown->isHidden();
    const bool autoRemove = preferences->GetBool("AutoRemoveUserNotifications", false);
    const auto restore = qScopeGuard([&] {
        preferences->SetBool("AutoRemoveUserNotifications", autoRemove);
        shown->setVisible(!shownWasHidden);
        mainWindow->setVisible(mainWasVisible);
    });
    preferences->SetBool("AutoRemoveUserNotifications", true);
    preferences->SetInt("NotificationTime", 2);
    mainWindow->show();
    shown->show();
    shown->raise();
    ASSERT_TRUE(tree->isVisible());

    const auto contains = [&](const QString& text) {
        for (int i = 0; i < tree->topLevelItemCount(); ++i) {
            if (tree->topLevelItem(i)->text(2).contains(text)) {
                return true;
            }
        }
        return false;
    };
    const auto send = [&](const char* text) {
        observer->sendLog("ExpiryTest", text, Base::LogStyle::Notification,
                          Base::IntendedRecipient::User, Base::ContentType::Translated);
    };
    const auto oldText = QStringLiteral("old expiry item");
    const auto newText = QStringLiteral("new expiry item");

    QEventLoop popupLoop;
    class PopupFilter: public QObject
    {
    public:
        QEventLoop* loop = nullptr;
        bool seen = false;
        bool eventFilter(QObject* object, QEvent* event) override
        {
            auto* label = qobject_cast<QLabel*>(object);
            if (event->type() == QEvent::Show && label
                && object->inherits("Gui::NotificationLabel")
                && label->text().contains(QStringLiteral("old expiry item"))) {
                seen = true;
                QTimer::singleShot(0, loop, &QEventLoop::quit);
            }
            return false;
        }
    } filter;
    filter.loop = &popupLoop;
    qApp->installEventFilter(&filter);
    const auto removeFilter = qScopeGuard([&] { qApp->removeEventFilter(&filter); });
    const auto deadline = tests::scaledTimeout(std::chrono::seconds(10));
    QTimer::singleShot(deadline, &popupLoop, &QEventLoop::quit);
    send("old expiry item");
    ASSERT_TRUE(contains(oldText));
    popupLoop.exec();
    ASSERT_TRUE(filter.seen);

    bool deleted = false;
    QTimer choose;
    choose.setSingleShot(true);
    QObject::connect(&choose, &QTimer::timeout, &choose, [&] {
        if (auto* menu = qobject_cast<QMenu*>(QApplication::activePopupWidget())) {
            // NotificationArea's context menu makes Delete All its default action.
            if (auto* action = menu->defaultAction(); action && action->isEnabled()
                && contains(oldText)) {
                action->trigger();
                deleted = true;
            }
            menu->close();
        }
    });
    QTimer menuTimeout;
    menuTimeout.setSingleShot(true);
    QObject::connect(&menuTimeout, &QTimer::timeout, area, [] {
        if (auto* menu = qobject_cast<QMenu*>(QApplication::activePopupWidget())) {
            menu->close();
        }
    });
    choose.start(0);
    menuTimeout.start(deadline);
    const QPoint point = area->rect().center();
    QMouseEvent click(QEvent::MouseButtonPress, point, area->mapToGlobal(point),
                      Qt::RightButton, Qt::RightButton, Qt::NoModifier);
    {
        DeadlockWatchdog watchdog(std::chrono::seconds(60));
        QApplication::sendEvent(area, &click);
    }
    choose.stop();
    menuTimeout.stop();
    ASSERT_TRUE(deleted);
    ASSERT_FALSE(contains(oldText));

    send("new expiry item");
    ASSERT_TRUE(contains(newText));
    QEventLoop expiryLoop;
    bool removed = false;
    const auto connection = QObject::connect(
        tree->model(), &QAbstractItemModel::rowsRemoved, tree, [&](const QModelIndex&, int, int) {
            if (!contains(newText)) {
                removed = true;
                expiryLoop.quit();
            }
        }
    );
    const auto disconnect = qScopeGuard([&] { QObject::disconnect(connection); });
    QTimer::singleShot(deadline, &expiryLoop, &QEventLoop::quit);
    expiryLoop.exec();
    EXPECT_TRUE(removed) << "the later notification did not expire";
    EXPECT_FALSE(contains(newText));
}

TEST_F(NotificationAreaReentrancyTest, warningRaisedWhileNotificationShowsDoesNotDeadlock)
{
    auto* mainWindow = Gui::MainWindow::getInstance();
    ASSERT_NE(mainWindow, nullptr);
    ASSERT_TRUE(hasNotificationArea(mainWindow));

    WarnWhileNotificationShows filter;
    qApp->installEventFilter(&filter);
    const auto removeFilter = qScopeGuard([&] { qApp->removeEventFilter(&filter); });

    {
        DeadlockWatchdog watchdog(std::chrono::seconds(60));
        Base::Console().warning("NotificationAreaReentrancy: first warning\n");
        // The area collects warnings for 250 ms before it shows them.
        processEventsFor(10000, &filter.warned);
        // Let the area also show the warning raised from the popup.
        processEventsFor(1000);
    }

    EXPECT_TRUE(filter.warned) << "the notification popup was never shown";
}

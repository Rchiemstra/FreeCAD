// SPDX-License-Identifier: LGPL-2.1-or-later

#include <gtest/gtest.h>

#include <App/Application.h>
#include <App/Document.h>
#include <App/DocumentCommand.h>
#include <App/DocumentCommandHandle.h>
#include <App/DocumentExecutionLane.h>
#include <App/DocumentHandle.h>
#include <Base/Console.h>
#include <Base/Parameter.h>
#include <Gui/Application.h>
#include <Gui/DockWindowManager.h>
#include <Gui/MainWindow.h>
#include <Gui/NotificationArea.h>
#include <Gui/private/NotificationDispatch.h>
#include <src/App/InitApplication.h>
#include <src/TimeScale.h>

#include <QAbstractButton>
#include <QAbstractItemModel>
#include <QApplication>
#include <QDockWidget>
#include <QElapsedTimer>
#include <QEvent>
#include <QEventLoop>
#include <QLabel>
#include <QMenu>
#include <QMouseEvent>
#include <QMessageBox>
#include <QPointer>
#include <QScopeGuard>
#include <QStatusBar>
#include <QThread>
#include <QTimer>
#include <QTreeWidget>
#include <QUuid>
#include <QWidget>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <utility>

namespace App::Internal
{
class DocumentExecutionLaneTestAccess
{
public:
    static void setTerminalSnapshotVisibleHook(void (*hook)()) noexcept
    {
        DocumentExecutionLane::_terminalSnapshotVisibleTestHook.store(hook, std::memory_order_release);
    }
};
}  // namespace App::Internal

namespace
{

struct CloseCompletionProbe
{
    std::mutex mutex;
    std::optional<App::DocumentCommandHandle> handle;
    std::promise<void> completed;
    App::DocumentCommandState expected {App::DocumentCommandState::Completed};
    bool signalled = false;

    void observe()
    {
        std::lock_guard lock(mutex);
        if (handle && !signalled && handle->status().state == expected) {
            signalled = true;
            completed.set_value();
        }
    }
};

std::atomic<std::shared_ptr<CloseCompletionProbe>> closeCompletionProbe;

void observeCloseCompletion() noexcept
{
    if (const auto probe = closeCompletionProbe.load(std::memory_order_acquire)) {
        try {
            probe->observe();
        }
        catch (...) {
            // A failed observation is reported by the bounded test wait.
        }
    }
}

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

// While it exists the application counts as opening a document for the user. A
// critical message then asks for a confirmation.
class UserInitiatedOpen
{
public:
    UserInitiatedOpen()
        : previous(Gui::Application::Instance->testStatus(status))
    {
        Gui::Application::Instance->setStatus(status, true);
    }

    ~UserInitiatedOpen()
    {
        Gui::Application::Instance->setStatus(status, previous);
    }

    UserInitiatedOpen(const UserInitiatedOpen&) = delete;
    UserInitiatedOpen(UserInitiatedOpen&&) = delete;
    UserInitiatedOpen& operator=(const UserInitiatedOpen&) = delete;
    UserInitiatedOpen& operator=(UserInitiatedOpen&&) = delete;

private:
    static constexpr auto status = Gui::Application::UserInitiatedOpenDocument;
    bool previous;
};

// Answers every confirmation dialog with the given button and counts them. The
// optional action runs while the dialog is still open.
class ConfirmationAnswer
{
public:
    explicit ConfirmationAnswer(
        QMessageBox::StandardButton button,
        std::function<void()> whileOpen = {}
    )
    {
        QObject::connect(&timer, &QTimer::timeout, &timer, [this, button, whileOpen] {
            if (auto* dialog = qobject_cast<QMessageBox*>(QApplication::activeModalWidget())) {
                ++dialogs;
                if (whileOpen) {
                    whileOpen();
                }
                // The dialog reports the clicked button, not the result code.
                dialog->button(button)->click();
            }
        });
        timer.start(10);
    }

    int dialogs = 0;

private:
    QTimer timer;
};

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

TEST(NotificationDispatchDeathTest, MissingApplicationDropsDelivery)
{
    const auto previousStyle = ::testing::FLAGS_gtest_death_test_style;
    const auto restoreStyle = qScopeGuard([&] {
        ::testing::FLAGS_gtest_death_test_style = previousStyle;
    });
    ::testing::FLAGS_gtest_death_test_style = "threadsafe";
    ASSERT_EXIT(
        {
            if (QCoreApplication::instance()) {
                std::exit(EXIT_FAILURE);
            }
            bool delivered = false;
            auto accepting = std::make_shared<std::atomic_bool>(true);
            Gui::Internal::dispatchNotification(accepting, [&] { delivered = true; });
            std::exit(delivered ? EXIT_FAILURE : EXIT_SUCCESS);
        },
        ::testing::ExitedWithCode(EXIT_SUCCESS),
        ""
    );
}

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

TEST_F(NotificationAreaReentrancyTest, criticalRestoreConfirmationReturnsNormally)
{
    auto* mainWindow = Gui::MainWindow::getInstance();
    ASSERT_NE(mainWindow, nullptr);
    ASSERT_TRUE(hasNotificationArea(mainWindow));
    auto* observer = Base::Console().get("NotificationAreaObserver");
    ASSERT_NE(observer, nullptr);

    const UserInitiatedOpen userInitiatedOpen;
    ConfirmationAnswer answer(QMessageBox::No);
    {
        DeadlockWatchdog watchdog(std::chrono::seconds(60));
        observer->sendLog("test", "critical restore", Base::LogStyle::Critical,
                          Base::IntendedRecipient::User, Base::ContentType::Translated);
    }
    EXPECT_EQ(answer.dialogs, 1);
}

// "Yes" skips the confirmation of all further critical messages, but only until
// a document has finished its restore.
TEST_F(NotificationAreaReentrancyTest, skippedConfirmationIsAskedAgainAfterRestore)
{
    ASSERT_TRUE(hasNotificationArea(Gui::MainWindow::getInstance()));
    auto* observer = Base::Console().get("NotificationAreaObserver");
    ASSERT_NE(observer, nullptr);
    const auto sendCritical = [observer](const char* text) {
        observer->sendLog("test", text, Base::LogStyle::Critical,
                          Base::IntendedRecipient::User, Base::ContentType::Translated);
    };

    const std::string name = App::GetApplication().getUniqueDocumentName("NotificationRestore");
    auto* document = App::GetApplication().newDocument(name.c_str(), name.c_str());
    ASSERT_NE(document, nullptr);
    const auto finishRestore = [document] {
        App::GetApplication().signalFinishRestoreDocument(*document);
    };
    // The next test must be asked again, whatever happens here.
    const auto cleanUp = qScopeGuard([&] {
        finishRestore();
        App::GetApplication().closeDocument(name.c_str());
    });

    const UserInitiatedOpen userInitiatedOpen;
    DeadlockWatchdog watchdog(std::chrono::seconds(60));
    {
        ConfirmationAnswer answer(QMessageBox::Yes);
        sendCritical("critical restore, asked");
        EXPECT_EQ(answer.dialogs, 1);
        sendCritical("critical restore, not asked");
        EXPECT_EQ(answer.dialogs, 1) << "the answer Yes was ignored";
    }

    finishRestore();
    ConfirmationAnswer answer(QMessageBox::No);
    sendCritical("critical restore of the next document");
    EXPECT_EQ(answer.dialogs, 1) << "the confirmation was not armed again";
}

// The confirmation dialog runs its own event loop. The area can be destroyed
// there, for example when the main window closes.
TEST_F(NotificationAreaReentrancyTest, areaDestroyedWhileConfirmationIsOpen)
{
    // A second area takes the place of the area of the main window in the list
    // of dock windows. Put the original entry back afterwards.
    constexpr const char* dockName = "Std_NotificationView";
    auto* dockWindows = Gui::DockWindowManager::instance();
    const QPointer<QWidget> panel = dockWindows->findRegisteredDockWindow(dockName);
    ASSERT_FALSE(panel.isNull());
    const bool panelWasHidden = panel->isHidden();
    dockWindows->unregisterDockWindow(dockName);
    const auto restorePanel = qScopeGuard([&] {
        dockWindows->unregisterDockWindow(dockName);
        dockWindows->registerDockWindow(dockName, panel);
        panel->setHidden(panelWasHidden);
    });

    const QPointer<Gui::NotificationArea> area = new Gui::NotificationArea();
    const QPointer<QWidget> areaPanel = dockWindows->findRegisteredDockWindow(dockName);
    ASSERT_FALSE(areaPanel.isNull());
    ASSERT_NE(areaPanel, panel);

    const UserInitiatedOpen userInitiatedOpen;
    {
        DeadlockWatchdog watchdog(std::chrono::seconds(60));
        ConfirmationAnswer answer(QMessageBox::Yes, [area] { delete area.data(); });
        area->pushNotification(
            QStringLiteral("test"),
            QStringLiteral("critical restore"),
            Base::LogStyle::Critical
        );
        EXPECT_EQ(answer.dialogs, 1);
    }
    EXPECT_TRUE(area.isNull());

    QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    EXPECT_TRUE(areaPanel.isNull());
    EXPECT_EQ(dockWindows->findRegisteredDockWindow(dockName), nullptr);
}

// Exercise the observer's own worker-to-GUI dispatch and popup timer.
TEST_F(NotificationAreaReentrancyTest, queuedDeliveriesKeepOrderAndArmTimer)
{
    auto* observer = Base::Console().get("NotificationAreaObserver");
    ASSERT_NE(observer, nullptr);
    auto* mainWindow = Gui::MainWindow::getInstance();
    auto* panel = mainWindow->findChild<QWidget*>(QStringLiteral("Notifications"));
    ASSERT_NE(panel, nullptr);
    auto* dock = qobject_cast<QDockWidget*>(panel->parentWidget());
    QWidget* shown = dock ? static_cast<QWidget*>(dock) : panel;
    const bool mainWasVisible = mainWindow->isVisible();
    const bool shownWasHidden = shown->isHidden();
    const auto restoreVisibility = qScopeGuard([&] {
        shown->setVisible(!shownWasHidden);
        mainWindow->setVisible(mainWasVisible);
    });
    mainWindow->show();
    shown->show();
    shown->raise();
    auto* table = panel->findChild<QTreeWidget*>();
    ASSERT_NE(table, nullptr);
    ASSERT_TRUE(table->isVisible());

    const QString notifier = QStringLiteral("thread-dispatch-test-")
        + QUuid::createUuid().toString();
    const std::string notifierName = notifier.toStdString();
    QEventLoop loop;
    class PopupFilter: public QObject
    {
    public:
        PopupFilter(const QString& name, QEventLoop& eventLoop)
            : notifier(name), loop(eventLoop)
        {}
        bool eventFilter(QObject* watched, QEvent* event) override
        {
            if (event->type() == QEvent::Show && watched->inherits("Gui::NotificationLabel")) {
                auto* label = qobject_cast<QLabel*>(watched);
                if (label && label->text().contains(notifier)) {
                    shown = true;
                    onGuiThread = QThread::currentThread() == qApp->thread();
                    loop.quit();
                }
            }
            return false;
        }
        QString notifier;
        QEventLoop& loop;
        bool shown = false;
        bool onGuiThread = false;
    } filter(notifier, loop);
    qApp->installEventFilter(&filter);
    const auto removeFilter = qScopeGuard([&] { qApp->removeEventFilter(&filter); });

    std::atomic_bool insertionsOnGuiThread {true};
    const auto connection = QObject::connect(
        table->model(), &QAbstractItemModel::rowsInserted, table,
        [&insertionsOnGuiThread] {
            if (QThread::currentThread() != qApp->thread()) {
                insertionsOnGuiThread.store(false);
            }
        },
        Qt::DirectConnection
    );
    const auto disconnect = qScopeGuard([&] { QObject::disconnect(connection); });
    auto cancelled = std::make_shared<std::atomic_bool>(true);
    auto cancelledDeliveries = std::make_shared<std::atomic_int>(0);
    {
        DeadlockWatchdog watchdog(std::chrono::seconds(60));
        std::thread worker([observer, &notifierName, cancelled, cancelledDeliveries] {
            for (const char* text : {"first", "first", "second"}) {
                observer->sendLog(notifierName, text, Base::LogStyle::Warning,
                                  Base::IntendedRecipient::User, Base::ContentType::Translated);
            }
            Gui::Internal::dispatchNotification(cancelled, [cancelledDeliveries] {
                ++*cancelledDeliveries;
            });
        });
        worker.join();
    }
    for (int i = 0; i < table->topLevelItemCount(); ++i) {
        EXPECT_NE(table->topLevelItem(i)->text(1), notifier);
    }
    EXPECT_EQ(cancelledDeliveries->load(), 0);
    cancelled->store(false);

    QTimer timeout;
    timeout.setSingleShot(true);
    QObject::connect(&timeout, &QTimer::timeout, &loop, &QEventLoop::quit);
    timeout.start(tests::scaledTimeout(std::chrono::seconds(10)));
    if (!filter.shown) {
        loop.exec();
    }
    EXPECT_TRUE(filter.shown) << "the notification popup was never shown";
    EXPECT_TRUE(filter.onGuiThread);
    EXPECT_TRUE(insertionsOnGuiThread.load());
    EXPECT_EQ(cancelledDeliveries->load(), 0);

    int first = -1;
    int second = -1;
    int matchingRows = 0;
    for (int i = 0; i < table->topLevelItemCount(); ++i) {
        auto* item = table->topLevelItem(i);
        if (item->text(1) != notifier) {
            continue;
        }
        ++matchingRows;
        if (item->text(2).startsWith(QStringLiteral("first"))) {
            first = i;
            EXPECT_TRUE(item->text(2).contains(QStringLiteral("2")));
        }
        if (item->text(2) == QStringLiteral("second")) {
            second = i;
        }
    }
    EXPECT_EQ(matchingRows, 2);
    EXPECT_GE(first, 0);
    EXPECT_GE(second, 0);
    EXPECT_LT(second, first); // newest notifications appear first
}

// A GUI-origin close can be refused after admission when a close exclusion
// becomes active. Its terminal diagnostic must reach the visible panel.
TEST_F(NotificationAreaReentrancyTest, refusedCloseShowsOneNotificationAndSuccessfulCloseShowsNone)
{
    auto& application = App::GetApplication();
    const std::string name = application.getUniqueDocumentName("CloseNotification");
    auto* document = application.newDocument(name.c_str(), name.c_str());
    ASSERT_NE(document, nullptr);
    std::unique_ptr<App::Document::CloseExclusionScope> exclusion;
    fastsignals::scoped_connection admission = application.signalBeforeCloseDocumentAdmission.connect(
        [&](App::Document& target) {
            if (&target == document) {
                exclusion = std::make_unique<App::Document::CloseExclusionScope>(target);
            }
        });
    const auto cleanup = qScopeGuard([&] {
        admission.disconnect();
        exclusion.reset();
        if (application.getDocument(name.c_str())) {
            application.closeDocument(name.c_str());
        }
    });

    auto* mainWindow = Gui::MainWindow::getInstance();
    auto* panel = mainWindow->findChild<QWidget*>(QStringLiteral("Notifications"));
    ASSERT_NE(panel, nullptr);
    auto* dock = qobject_cast<QDockWidget*>(panel->parentWidget());
    QWidget* shown = dock ? static_cast<QWidget*>(dock) : panel;
    const bool mainWasVisible = mainWindow->isVisible();
    const bool shownWasHidden = shown->isHidden();
    const auto restoreVisibility = qScopeGuard([&] {
        shown->setVisible(!shownWasHidden);
        mainWindow->setVisible(mainWasVisible);
    });
    mainWindow->show();
    shown->show();
    auto* table = panel->findChild<QTreeWidget*>();
    ASSERT_NE(table, nullptr);
    QEventLoop popupLoop;
    class ClosePopupFilter: public QObject
    {
    public:
        ClosePopupFilter(QString name, QEventLoop& loop): name(std::move(name)), loop(loop) {}
        bool eventFilter(QObject* watched, QEvent* event) override
        {
            if (event->type() == QEvent::Show && watched->inherits("Gui::NotificationLabel")) {
                auto* label = qobject_cast<QLabel*>(watched);
                if (label && label->text().contains(name)) {
                    shown = true;
                    loop.quit();
                }
            }
            return false;
        }
        QString name;
        QEventLoop& loop;
        bool shown = false;
    } filter(QString::fromStdString(name), popupLoop);
    qApp->installEventFilter(&filter);
    const auto removeFilter = qScopeGuard([&] { qApp->removeEventFilter(&filter); });

    const auto handle = document->executionHandle();
    App::DocumentCommand close;
    close.kind = App::DocumentCommandKind::Close;
    close.document = handle.identity();
    close.notifyBeforeClose = true;
    auto submitHandle = handle;
    const auto firstProbe = std::make_shared<CloseCompletionProbe>();
    firstProbe->expected = App::DocumentCommandState::Failed;
    auto firstCompletion = firstProbe->completed.get_future();
    closeCompletionProbe.store(firstProbe, std::memory_order_release);
    App::Internal::DocumentExecutionLaneTestAccess::setTerminalSnapshotVisibleHook(
        &observeCloseCompletion);
    const auto resetHook = qScopeGuard([] {
        App::Internal::DocumentExecutionLaneTestAccess::setTerminalSnapshotVisibleHook(nullptr);
        closeCompletionProbe.store(nullptr, std::memory_order_release);
    });
    const auto first = submitHandle.trySubmit(close);
    ASSERT_TRUE(first.accepted()) << first.diagnostic;
    {
        std::lock_guard lock(firstProbe->mutex);
        firstProbe->handle.emplace(first.commandId, handle.identity());
    }
    firstProbe->observe();
    QTimer timeout;
    timeout.setSingleShot(true);
    QObject::connect(&timeout, &QTimer::timeout, &popupLoop, &QEventLoop::quit);
    timeout.start(tests::scaledTimeout(std::chrono::seconds(10)));
    if (!filter.shown) {
        popupLoop.exec();
    }
    ASSERT_TRUE(filter.shown) << "the close failure notification was not shown";
    ASSERT_EQ(firstCompletion.wait_for(tests::scaledTimeout(std::chrono::seconds(10))),
              std::future_status::ready) << "the refused close did not reach terminal state";
    ASSERT_TRUE(exclusion && document->isCloseExcluded());
    ASSERT_EQ(application.getDocument(name.c_str()), document);
    const App::DocumentCommandHandle firstHandle(first.commandId, handle.identity());
    EXPECT_EQ(firstHandle.status().state, App::DocumentCommandState::Failed);
    const auto countMatching = [&] {
        int count = 0;
        for (int i = 0; i < table->topLevelItemCount(); ++i) {
            const auto* item = table->topLevelItem(i);
            if (item->text(1) == QStringLiteral("Document")
                && item->text(2).contains(QString::fromStdString(name))) {
                ++count;
                EXPECT_EQ(
                    item->text(2),
                    QStringLiteral("Could not close document '%1': close was refused; the document may be busy or unavailable")
                        .arg(QString::fromStdString(name)));

            }
        }
        return count;
    };
    EXPECT_EQ(countMatching(), 1);

    admission.disconnect();
    exclusion.reset();
    QEventLoop closeLoop;
    bool deleted = false;
    fastsignals::scoped_connection deletion = application.signalDeleteDocument.connect(
        [&](const App::Document& closed) {
            if (&closed == document) {
                deleted = true;
                closeLoop.quit();
            }
        });
    const auto completionProbe = std::make_shared<CloseCompletionProbe>();
    auto completion = completionProbe->completed.get_future();
    closeCompletionProbe.store(completionProbe, std::memory_order_release);
    const auto second = submitHandle.trySubmit(close);
    ASSERT_TRUE(second.accepted()) << second.diagnostic;
    {
        std::lock_guard lock(completionProbe->mutex);
        completionProbe->handle.emplace(second.commandId, handle.identity());
    }
    // Cover a completion published before the target handle was installed.
    completionProbe->observe();
    QTimer closeTimeout;
    closeTimeout.setSingleShot(true);
    QObject::connect(&closeTimeout, &QTimer::timeout, &closeLoop, &QEventLoop::quit);
    closeTimeout.start(tests::scaledTimeout(std::chrono::seconds(10)));
    if (!deleted) {
        closeLoop.exec();
    }
    ASSERT_TRUE(deleted);
    EXPECT_EQ(application.getDocument(name.c_str()), nullptr);
    ASSERT_EQ(completion.wait_for(tests::scaledTimeout(std::chrono::seconds(10))),
              std::future_status::ready) << "the successful close did not reach terminal state";
    EXPECT_EQ(completionProbe->handle->status().state, App::DocumentCommandState::Completed);
    QCoreApplication::sendPostedEvents(nullptr, QEvent::MetaCall);
    EXPECT_EQ(countMatching(), 1);
}

// SPDX-License-Identifier: LGPL-2.1-or-later

#include <gtest/gtest.h>

#include <App/Application.h>
#include <App/Document.h>
#include <App/MainThreadSignal.h>
#include <App/PropertyStandard.h>
#include <Base/Console.h>
#include <Base/Interpreter.h>
#include <Base/Sequencer.h>
#include <Base/Writer.h>
#include <Gui/ApplicationPy.h>
#include <Gui/Application.h>
#include <Gui/Document.h>
#include <Gui/MainWindow.h>
#include <Gui/ProgressBar.h>
#include <Gui/ViewProvider.h>
#include <src/App/InitApplication.h>

#include "MainThreadHooks.h"

#include <QAbstractButton>
#include <QApplication>
#include <QEventLoop>
#include <QKeyEvent>
#include <QLabel>
#include <QMessageBox>
#include <QTimer>
#include <QtTest/QTest>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace
{

std::thread::id guiTestMainThread;

bool updateGuiTestIsMainThread()
{
    return std::this_thread::get_id() == guiTestMainThread;
}

void updateGuiTestInvokeOnMain(std::function<void()>&& fn, bool /*blocking*/)
{
    fn();
}

class ErrorLogCapture: public Base::ILogger
{
public:
    void sendLog(
        const std::string& /*notifiername*/,
        const std::string& msg,
        Base::LogStyle level,
        Base::IntendedRecipient /*recipient*/,
        Base::ContentType /*content*/) override
    {
        logs += msg;
        if (level == Base::LogStyle::Error || level == Base::LogStyle::Critical) {
            errors += msg;
        }
    }

    std::string errors;
    std::string logs;
};

class UpdateGuiThreadTest: public ::testing::Test
{
protected:
    static void SetUpTestSuite()
    {
        if (!QApplication::instance()) {
            static int argc = 1;
            static char name[] = "UpdateGuiThread";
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
        Gui::SequencerBar::instance()->getProgressBar();
    }

    void SetUp() override
    {
        guiTestMainThread = std::this_thread::get_id();
        hooks.emplace(&updateGuiTestIsMainThread, &updateGuiTestInvokeOnMain);
        Base::Console().attachObserver(&errors);
    }

    void TearDown() override
    {
        Base::Console().detachObserver(&errors);
        hooks.reset();
    }

    std::string callUpdateGui()
    {
        Base::PyGILStateLocker gil;
        PyObject* args = PyTuple_New(0);
        PyObject* result = Gui::ApplicationPy::sUpdateGui(nullptr, args);
        Py_DECREF(args);
        if (result) {
            const bool isNone = result == Py_None;
            Py_DECREF(result);
            return isNone ? "" : "updateGui did not return None";
        }
        PyObject *type = nullptr;
        PyObject *value = nullptr;
        PyObject *traceback = nullptr;
        PyErr_Fetch(&type, &value, &traceback);
        std::string message;
        if (value) {
            PyObject* text = PyObject_Str(value);
            if (text && PyUnicode_Check(text)) {
                message = PyUnicode_AsUTF8(text);
            }
            Py_XDECREF(text);
        }
        Py_XDECREF(type);
        Py_XDECREF(value);
        Py_XDECREF(traceback);
        return message.empty() ? "updateGui failed" : message;
    }

    ErrorLogCapture errors;
    std::optional<tests::ScopedMainThreadHooks> hooks;
};

class MouseMoveProbe: public QObject
{
public:
    MouseMoveProbe()
    {
        target.installEventFilter(this);
    }

    // The progress bar holds back mouse moves as long as its event filter is installed.
    bool moveIsDelivered()
    {
        delivered = false;
        QEvent event(QEvent::MouseMove);
        QCoreApplication::sendEvent(&target, &event);
        return delivered;
    }

    bool eventFilter(QObject* /*object*/, QEvent* event) override
    {
        if (event->type() == QEvent::MouseMove) {
            delivered = true;
            return true;
        }
        return false;
    }

private:
    QObject target;
    bool delivered {false};
};

// Lets every step of a sequencer update the progress bar.
class ScopedProgressUpdates
{
public:
    ScopedProgressUpdates()
    {
        Gui::SequencerBar::instance()->setUpdateInterval(0);
    }
    ~ScopedProgressUpdates()
    {
        Gui::SequencerBar::instance()->setUpdateInterval(100);
    }
    ScopedProgressUpdates(const ScopedProgressUpdates&) = delete;
    ScopedProgressUpdates& operator=(const ScopedProgressUpdates&) = delete;
};

void processQueuedCalls()
{
    QCoreApplication::sendPostedEvents();
    QCoreApplication::processEvents();
}

bool runWorkerProgressStep(size_t steps, const char* label, const std::function<void()>& verify)
{
    std::mutex mutex;
    std::condition_variable condition;
    bool updated = false;
    bool finish = false;
    std::thread worker([&] {
        Base::SequencerLauncher launcher(label, steps);
        launcher.next();
        {
            std::lock_guard lock(mutex);
            updated = true;
        }
        condition.notify_all();
        std::unique_lock lock(mutex);
        condition.wait(lock, [&] { return finish; });
    });
    bool complete = false;
    {
        std::unique_lock lock(mutex);
        complete = condition.wait_for(lock, std::chrono::seconds(5), [&] { return updated; });
    }
    if (complete) {
        processQueuedCalls();
        verify();
    }
    {
        std::lock_guard lock(mutex);
        finish = true;
    }
    condition.notify_all();
    worker.join();
    processQueuedCalls();
    return complete;
}

}  // namespace

TEST_F(UpdateGuiThreadTest, updateGuiOnMainThreadPumpsWithoutError)
{
    bool eventProcessed = false;
    QTimer::singleShot(0, [&] { eventProcessed = true; });
    const std::string message = callUpdateGui();
    EXPECT_TRUE(eventProcessed);
    EXPECT_TRUE(message.empty()) << message;
    EXPECT_TRUE(errors.errors.empty()) << errors.errors;
}

TEST_F(UpdateGuiThreadTest, updateGuiOffMainThreadIsSilent)
{
    std::atomic<bool> eventProcessed {false};
    QTimer::singleShot(0, [&] { eventProcessed = true; });
    std::string message;
    std::thread worker([this, &message] {
        message = callUpdateGui();
    });
    worker.join();
    EXPECT_TRUE(message.empty()) << message;
    EXPECT_EQ(errors.errors.find("main thread"), std::string::npos) << errors.errors;
    EXPECT_TRUE(errors.logs.empty()) << errors.logs;
    EXPECT_FALSE(eventProcessed.load());
    QApplication::processEvents();
    EXPECT_TRUE(eventProcessed.load());
}

TEST_F(UpdateGuiThreadTest, viewPropertyNotificationsRunOnGuiThread)
{
    // Use the application's real dispatcher and a detached provider so the
    // probe observes thread affinity without changing live widgets.
    hooks.reset();
    Gui::ViewProvider provider;
    App::PropertyBool property;
    auto* app = Gui::Application::Instance;
    const auto guiThread = std::this_thread::get_id();
    std::vector<std::pair<std::thread::id, bool>> observed;
    fastsignals::scoped_connection connection(app->signalChangedObject.connect(
        [&](const Gui::ViewProvider& vp, const App::Property& prop) {
            if (&vp == &provider && &prop == &property) {
                observed.emplace_back(std::this_thread::get_id(),
                                      app->currentNotificationIsPropertyStatusChange(vp, prop));
            }
        }));

    QEventLoop loop;
    std::thread worker([&] {
        EXPECT_NO_THROW(app->notifyChangedObject(provider, property));
        EXPECT_NO_THROW(app->notifyPropertyStatusChangedObject(provider, property));
        QMetaObject::invokeMethod(&loop, &QEventLoop::quit, Qt::QueuedConnection);
    });
    loop.exec();
    worker.join();

    ASSERT_EQ(observed.size(), 2U);
    EXPECT_EQ(observed[0], std::make_pair(guiThread, false));
    EXPECT_EQ(observed[1], std::make_pair(guiThread, true));
    EXPECT_FALSE(app->currentNotificationIsPropertyStatusChange(provider, property));
}

TEST_F(UpdateGuiThreadTest, progressChangesDeferPainting)
{
    class PaintObserver: public QObject
    {
    public:
        int paints {0};
        bool eventFilter(QObject*, QEvent* event) override
        {
            if (event->type() == QEvent::Paint) {
                ++paints;
            }
            return false;
        }
    } observer;

    Gui::ProgressBar bar(Gui::SequencerBar::instance());
    bar.installEventFilter(&observer);
    bar.setRange(0, 100);
    bar.setValue(0);
    bar.show();
    // The window system maps and exposes the window asynchronously; on a
    // loaded X server the first paint can take more than one event turn.
    ASSERT_TRUE(QTest::qWaitForWindowExposed(&bar));
    ASSERT_TRUE(QTest::qWaitFor([&] { return observer.paints > 0; }));

    const auto checkDeferred = [&](const auto& change) {
        observer.paints = 0;
        change();
        EXPECT_EQ(observer.paints, 0) << "progress must not paint inside model work";
        QApplication::processEvents();
        EXPECT_GT(observer.paints, 0) << "progress must paint on the next event turn";
    };
    checkDeferred([&] {
        EXPECT_TRUE(QMetaObject::invokeMethod(
            &bar, "setValueEx", Qt::DirectConnection, Q_ARG(int, 50)));
    });
    EXPECT_EQ(bar.value(), 50);
    checkDeferred([&] {
        EXPECT_TRUE(QMetaObject::invokeMethod(&bar, "resetEx", Qt::DirectConnection));
    });
    EXPECT_EQ(bar.value(), -1);
    bar.setValue(50);
    QApplication::processEvents();
    checkDeferred([&] {
        EXPECT_TRUE(QMetaObject::invokeMethod(
            &bar, "setRangeEx", Qt::DirectConnection, Q_ARG(int, 0), Q_ARG(int, 10)));
    });
    EXPECT_EQ(bar.maximum(), 10);
    bar.setUpdatesEnabled(false);
    EXPECT_TRUE(QMetaObject::invokeMethod(&bar, "resetEx", Qt::DirectConnection));
    EXPECT_FALSE(bar.updatesEnabled());
}

TEST_F(UpdateGuiThreadTest, progressIndicatorOffMainThreadDoesNotLogOrThrow)
{
    std::string message;
    std::thread worker([&message] {
        Base::PyGILStateLocker gil;
        PyObject* module = PyImport_AddModule("__main__");
        PyObject* globals = PyModule_GetDict(module);
        PyObject* result = PyRun_String(
            "import FreeCAD\n"
            "indicator = FreeCAD.Base.ProgressIndicator()\n"
            "indicator.start('owner progress', 3)\n"
            "indicator.next()\n"
            "indicator.next()\n"
            "indicator.stop()\n",
            Py_file_input,
            globals,
            globals);
        if (!result) {
            PyObject *type = nullptr;
            PyObject *value = nullptr;
            PyObject *traceback = nullptr;
            PyErr_Fetch(&type, &value, &traceback);
            if (value) {
                PyObject* text = PyObject_Str(value);
                if (text && PyUnicode_Check(text)) {
                    message = PyUnicode_AsUTF8(text);
                }
                Py_XDECREF(text);
            }
            Py_XDECREF(type);
            Py_XDECREF(value);
            Py_XDECREF(traceback);
            if (message.empty()) {
                message = "progress indicator failed";
            }
        }
        else {
            Py_DECREF(result);
        }
    });
    worker.join();
    EXPECT_TRUE(message.empty()) << message;
    EXPECT_EQ(errors.errors.find("main thread"), std::string::npos) << errors.errors;

    std::string sequencerError;
    std::thread sequencer([&sequencerError] {
        try {
            Base::SequencerLauncher launcher("owner sequencer", 2);
            launcher.next();
            launcher.next();
        }
        catch (const Base::Exception& exception) {
            sequencerError = exception.what();
        }
    });
    sequencer.join();
    EXPECT_TRUE(sequencerError.empty()) << sequencerError;
    EXPECT_TRUE(errors.errors.empty()) << errors.errors;
}

TEST_F(UpdateGuiThreadTest, workerSequencerQueuesGuiChangesUntilGuiThreadRuns)
{
    auto* sequencer = Gui::SequencerBar::instance();
    ASSERT_NE(sequencer->getProgressBar(), nullptr);
    QCoreApplication::sendPostedEvents();
    QCoreApplication::processEvents();
    ASSERT_FALSE(sequencer->isRunning());

    MouseMoveProbe probe;
    ASSERT_TRUE(probe.moveIsDelivered());

    std::mutex gateMutex;
    std::condition_variable gate;
    bool started = false;
    bool release = false;
    std::thread worker([&] {
        Base::SequencerLauncher launcher("worker sequencer", 1);
        {
            std::lock_guard lock(gateMutex);
            started = true;
        }
        gate.notify_all();
        std::unique_lock lock(gateMutex);
        gate.wait(lock, [&] { return release; });
    });
    {
        std::unique_lock lock(gateMutex);
        const bool ready = gate.wait_for(
            lock,
            std::chrono::seconds(5),
            [&] { return started; }
        );
        EXPECT_TRUE(ready);
    }

    // The worker must not install the progress event filter itself. Until the
    // GUI thread runs queued work, its own event filter sees the event.
    const bool deliveredBeforeGuiRuns = probe.moveIsDelivered();
    {
        std::lock_guard lock(gateMutex);
        release = true;
    }
    gate.notify_all();
    worker.join();
    QCoreApplication::sendPostedEvents();
    QCoreApplication::processEvents();

    EXPECT_TRUE(deliveredBeforeGuiRuns);
    EXPECT_TRUE(probe.moveIsDelivered());
}

TEST_F(UpdateGuiThreadTest, queuedCallsOfFinishedWorkerStepDoNotChangeNextStep)
{
    auto* sequencer = Gui::SequencerBar::instance();
    auto* bar = sequencer->getProgressBar();
    ASSERT_NE(bar, nullptr);
    auto* message = Gui::MainWindow::getInstance()->findChild<QLabel*>(QStringLiteral("actionLabel"));
    ASSERT_NE(message, nullptr);
    processQueuedCalls();
    ASSERT_FALSE(sequencer->isRunning());
    MouseMoveProbe probe;
    ASSERT_TRUE(probe.moveIsDelivered());
    const ScopedProgressUpdates updates;
    const auto runWorkerStep = [] {
        std::thread worker([] {
            Base::SequencerLauncher launcher("worker step", 3);
            launcher.next();
        });
        worker.join();
    };

    // The calls of the worker step are still queued when the next step starts.
    runWorkerStep();
    {
        Base::SequencerLauncher launcher("gui step", 7);
        launcher.next();
        ASSERT_FALSE(probe.moveIsDelivered());
        processQueuedCalls();
        EXPECT_FALSE(probe.moveIsDelivered());
        EXPECT_EQ(bar->maximum(), 7);
        EXPECT_EQ(bar->value(), 2);
        EXPECT_EQ(message->text(), QStringLiteral("gui step"));
    }
    EXPECT_TRUE(probe.moveIsDelivered());
    EXPECT_TRUE(message->text().isEmpty());

    // The same, but now they first run after the next step has ended, too.
    runWorkerStep();
    {
        Base::SequencerLauncher launcher("gui step", 7);
        launcher.next();
    }
    processQueuedCalls();
    EXPECT_TRUE(probe.moveIsDelivered());
    EXPECT_TRUE(message->text().isEmpty());
    EXPECT_FALSE(bar->isVisible());

    // A worker step whose calls are not outdated still takes the bar and gives it back.
    EXPECT_TRUE(runWorkerProgressStep(3, "worker step", [&] {
        EXPECT_FALSE(probe.moveIsDelivered());
        EXPECT_EQ(bar->maximum(), 3);
        EXPECT_EQ(message->text(), QStringLiteral("worker step"));
    }));
    EXPECT_TRUE(probe.moveIsDelivered());
    EXPECT_TRUE(message->text().isEmpty());
}

TEST_F(UpdateGuiThreadTest, workerSequencerProgressUpdatesAreQueuedToGuiThread)
{
    auto* sequencer = Gui::SequencerBar::instance();
    auto* bar = static_cast<Gui::ProgressBar*>(sequencer->getProgressBar());
    ASSERT_NE(bar, nullptr);
    QCoreApplication::sendPostedEvents();
    QCoreApplication::processEvents();
    ASSERT_FALSE(sequencer->isRunning());
    const ScopedProgressUpdates updates;

    const auto expectProgress = [bar](int expected) {
        EXPECT_EQ(bar->value(), expected);
        EXPECT_EQ(bar->maximum(), 2);
    };

    bar->setUserEnabled(true);
    bar->hide();
    QCoreApplication::processEvents();
    ASSERT_TRUE(runWorkerProgressStep(2, nullptr, [&] { expectProgress(2); }));

    auto* window = Gui::MainWindow::getInstance();
    ASSERT_NE(window, nullptr);
    const bool windowWasVisible = window->isVisible();
    if (!windowWasVisible) {
        window->show();
        QCoreApplication::processEvents();
    }
    bar->show();
    QCoreApplication::processEvents();
    ASSERT_TRUE(bar->isVisible());
    ASSERT_TRUE(runWorkerProgressStep(2, "worker visible update", [&] { expectProgress(2); }));
    bar->hide();

    ASSERT_TRUE(runWorkerProgressStep(0, "worker unknown steps", [bar] {
        EXPECT_EQ(bar->minimum(), 0);
        EXPECT_EQ(bar->maximum(), 0);
        EXPECT_EQ(bar->value(), 0);
    }));

    {
        Base::SequencerLauncher launcher("gui sequencer", 1);
        EXPECT_TRUE(sequencer->isBlocking());
        QObject target;
        QKeyEvent escape(QEvent::KeyPress, Qt::Key_Escape, Qt::NoModifier);
        QCoreApplication::sendEvent(&target, &escape);
        EXPECT_TRUE(sequencer->wasCanceled());
        QTimer::singleShot(0, [] {
            auto* box = qobject_cast<QMessageBox*>(QApplication::activeModalWidget());
            if (box) {
                box->button(QMessageBox::No)->click();
            }
        });
        sequencer->checkAbort();
        EXPECT_FALSE(sequencer->wasCanceled());
    }
    QCoreApplication::sendPostedEvents();
    QCoreApplication::processEvents();
    if (!windowWasVisible) {
        window->hide();
        QCoreApplication::processEvents();
    }
    EXPECT_TRUE(errors.errors.empty()) << errors.errors;
}

TEST_F(UpdateGuiThreadTest, guiDocumentSaveReleasesGilBeforeBlockingInvoke)
{
    App::DocumentInitFlags flags;
    flags.createView = false;
    auto* document = App::GetApplication().newDocument("GuiSaveGil", "", flags);
    ASSERT_NE(document, nullptr);
    auto* guiDocument = Gui::Application::Instance->getDocument(document);
    ASSERT_NE(guiDocument, nullptr);

    struct SaveInvokeProbe {};
    App::MainThreadSignalConfig::setHooks(
        &updateGuiTestIsMainThread,
        [](std::function<void()>&&, bool blocking) {
            EXPECT_TRUE(blocking);
            EXPECT_FALSE(PyGILState_Check());
            // Inspect the caller before any invoke hook can release the GIL.
            // Stop here so a regression fails without deadlocking the test.
            throw SaveInvokeProbe {};
        });
    for (const bool withGil : {false, true}) {
        std::thread worker([&] {
            std::optional<Base::PyGILStateLocker> gil;
            if (withGil) {
                gil.emplace();
            }
            Base::StringWriter writer;
            EXPECT_THROW(guiDocument->SaveDocFile(writer), SaveInvokeProbe);
            EXPECT_EQ(PyGILState_Check() != 0, withGil);
        });
        worker.join();
    }
    App::MainThreadSignalConfig::setHooks(
        &updateGuiTestIsMainThread, &updateGuiTestInvokeOnMain);
    App::GetApplication().closeDocument("GuiSaveGil");
}

// SPDX-License-Identifier: LGPL-2.1-or-later

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <sstream>
#include <stdexcept>
#include <stop_token>
#include <thread>
#include <iostream>
#include <string>
#include <utility>
#include <vector>

#include <zipios++/zipfile.h>
#include <zipios++/zipoutputstream.h>

#include <QAbstractButton>
#include <QApplication>
#include <QCheckBox>
#include <QCloseEvent>
#include <QCoreApplication>
#include <QDialog>
#include <QDir>
#include <QEvent>
#include <QEventLoop>
#include <QPointer>
#include <QScopeGuard>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QMessageBox>
#include <QMetaObject>
#include <QProcess>
#include <QProcessEnvironment>
#include <QTemporaryDir>
#include <QTimer>

#include <App/Application.h>
#include <App/AutoTransaction.h>
#include <App/Document.h>
#include <App/CollaborativeOperationRegistry.h>
#include <App/DocumentCollaborationService.h>
#include <App/DocumentExecutionLane.h>
#include <App/DocumentExecutionStall.h>
#include <App/DocumentWouldBlock.h>
#include <App/FeatureTest.h>
#include <App/MainThreadSignal.h>
#include <App/RecoverySnapshot.h>
#include <App/ScopedDocumentMutation.h>
#include <App/DocumentObject.h>
#include <App/PropertyLinks.h>
#include <Base/Console.h>
#include <Base/Exception.h>
#include <Gui/Application.h>
#include <Gui/AutoSaver.h>
#include <Gui/DocumentExecutionIngress.h>
#include <Gui/RecoveryWriteExecutor.h>
#include <Gui/Command.h>
#include <Gui/Document.h>
#include <Gui/EditorView.h>
#include <Gui/MainWindow.h>
#include <Gui/MDIView.h>
#include <Gui/Selection/Selection.h>
#include <Gui/TextEdit.h>
#include <App/private/CollaborativeOperationRegistryInternal.h>
#include <src/App/InitApplication.h>
#include <src/TimeScale.h>

namespace Gui::Test
{
GuiExport bool canonicalPathCheckForTesting(App::Document* document = nullptr);
}

namespace
{

// Run once inside each real save dialog's nested event loop, after it is shown.
// Prompt indexes are one-based so a test can answer the re-preflight question
// differently from the first decision.
class SavePromptHandler: public QObject
{
public:
    using SaveAction = std::function<void(int, QMessageBox*)>;
    using OtherAction = std::function<void(QDialog*)>;

    explicit SavePromptHandler(SaveAction saveAction, OtherAction otherAction = {})
        : saveAction(std::move(saveAction))
        , otherAction(std::move(otherAction))
    {
        qApp->installEventFilter(this);
    }

    ~SavePromptHandler() override
    {
        qApp->removeEventFilter(this);
    }

    int prompts {0};

protected:
    bool eventFilter(QObject* watched, QEvent* event) override
    {
        auto* dialog = qobject_cast<QDialog*>(watched);
        if (event->type() == QEvent::Show && dialog && dialog->isModal()) {
            QTimer::singleShot(0, dialog, [this, dialog] {
                EXPECT_EQ(QApplication::activeModalWidget(), dialog);
                auto* box = qobject_cast<QMessageBox*>(dialog);
                if (box && box->objectName() == QLatin1String("confirmSave")) {
                    ++prompts;
                    if (saveAction) {
                        saveAction(prompts, box);
                    }
                    else {
                        box->reject();
                    }
                }
                else if (otherAction) {
                    otherAction(dialog);
                }
                else {
                    ADD_FAILURE() << "Unexpected modal dialog: "
                                  << dialog->windowTitle().toStdString();
                    dialog->reject();
                }
            });
        }
        return QObject::eventFilter(watched, event);
    }

private:
    SaveAction saveAction;
    OtherAction otherAction;
};

class PassiveCloseCallback: public Gui::MDIView
{
public:
    explicit PassiveCloseCallback(std::function<void()> callback)
        : Gui::MDIView(nullptr, nullptr)
        , callback(std::move(callback))
    {}

    bool canClose() override
    {
        if (callback) {
            std::exchange(callback, {})();
        }
        return true;
    }

private:
    std::function<void()> callback;
};

class HeldRecomputeFeature: public App::FeatureTest
{
public:
    bool canRecomputeOnWorker() const override
    {
        const App::Document* document = getDocument();
        if (!armed.load(std::memory_order_acquire) || !document
            || !document->isCollaborationOwnerThread()) {
            return false;
        }
        std::unique_lock lock(mutex);
        started = true;
        changed.notify_all();
        changed.wait(lock, [this] { return released; });
        return false;
    }

    void arm()
    {
        {
            std::lock_guard lock(mutex);
            started = false;
            released = false;
        }
        armed.store(true, std::memory_order_release);
    }

    bool waitUntilStarted(std::chrono::milliseconds timeout)
    {
        std::unique_lock lock(mutex);
        return changed.wait_for(lock, timeout, [this] { return started; });
    }

    void release()
    {
        {
            std::lock_guard lock(mutex);
            released = true;
        }
        changed.notify_all();
    }

private:
    mutable std::mutex mutex;
    mutable std::condition_variable changed;
    mutable bool started {false};
    mutable bool released {false};
    std::atomic_bool armed {false};
};

class CloseAllDocumentsTest: public ::testing::Test
{
protected:
    static void SetUpTestSuite()
    {
        if (!QApplication::instance()) {
            static int argc = 1;
            static char executable[] = "Gui_tests_run";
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
            new Gui::MainWindow;
        }
    }

    void SetUp() override
    {
        window = Gui::MainWindow::getInstance();
        wasVisible = window->isVisible();
        window->show();
        QApplication::processEvents();
        preferences = App::GetApplication().GetParameterGroupByPath(
            "User parameter:BaseApp/Preferences/General"
        );
        confirmAll = preferences->GetBool("ConfirmAll", false);
        preferences->SetBool("ConfirmAll", false);
        documentPreferences = App::GetApplication().GetParameterGroupByPath(
            "User parameter:BaseApp/Preferences/Document"
        );
        disableVersionCheck = documentPreferences->GetBool("DisableVersionCheckOnSave", false);
        documentPreferences->SetBool("DisableVersionCheckOnSave", true);
        ASSERT_TRUE(directory.isValid());
        // Establish this fixture's empty starting state even when earlier
        // suites intentionally retain documents. Keep close failures visible.
        std::vector<std::string> preexistingDocuments;
        for (const auto* doc : App::GetApplication().getDocuments()) {
            preexistingDocuments.emplace_back(doc->getName());
        }
        for (const auto& name : preexistingDocuments) {
            ASSERT_TRUE(App::GetApplication().closeDocument(name.c_str())) << name;
        }
        ASSERT_TRUE(App::GetApplication().getDocuments().empty());
    }

    void TearDown() override
    {
        for (const auto& name : names) {
            App::GetApplication().closeDocument(name.c_str());
        }
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        preferences->SetBool("ConfirmAll", confirmAll);
        documentPreferences->SetBool("DisableVersionCheckOnSave", disableVersionCheck);
        if (!wasVisible) {
            window->hide();
        }
    }

    App::Document* createDocument(const char* prefix, bool withView = true)
    {
        const auto name = App::GetApplication().getUniqueDocumentName(prefix);
        names.push_back(name);
        App::DocumentInitFlags flags;
        flags.createView = false;
        auto* doc = App::GetApplication().newDocument(name.c_str(), nullptr, flags);
        EXPECT_NE(doc, nullptr);
        if (doc) {
            auto* gui = Gui::Application::Instance->getDocument(doc);
            EXPECT_NE(gui, nullptr);
            if (gui && withView) {
                // Use a real document window without requiring an OpenGL context.
                auto* view = new Gui::MDIView(gui, nullptr);
                window->addWindow(view);
                window->setActiveWindow(view);
                EXPECT_EQ(window->activeWindow(), view);
            }
        }
        return doc;
    }

    void modifyDocument(App::Document* doc, const char* objectName = "UnsavedFeature")
    {
        ASSERT_NE(doc, nullptr);
        ASSERT_NE(doc->addObject("App::FeatureTest", objectName), nullptr);
        auto* gui = Gui::Application::Instance->getDocument(doc);
        ASSERT_NE(gui, nullptr);
        ASSERT_TRUE(gui->isModified());
    }

    void addDependencyLink(
        App::Document* owner,
        App::Document* dependency,
        const char* propertyName = "DependencyLink")
    {
        ASSERT_NE(owner, nullptr);
        ASSERT_NE(dependency, nullptr);
        auto* object = owner->getObject("UnsavedFeature");
        ASSERT_NE(object, nullptr);
        auto* link = dynamic_cast<App::PropertyXLink*>(
            object->addDynamicProperty("App::PropertyXLink", propertyName));
        ASSERT_NE(link, nullptr);
        auto* target = dependency->getObject("UnsavedFeature");
        ASSERT_NE(target, nullptr);
        link->setValue(target);
    }

    void linkAndMakeSynchronous(
        App::Document* owner,
        App::Document* dependency,
        const char* propertyName = "DependencyLink")
    {
        addDependencyLink(owner, dependency, propertyName);
        dependency->shutdownExecutionLane();
        ASSERT_EQ(dependency->executionLane(), nullptr);
    }

    App::Document* createSavedDependency(const char* prefix)
    {
        auto* doc = createDocument(prefix);
        if (doc) {
            modifyDocument(doc);
            doc->purgeTouched();
            saveBaseline(doc);
        }
        return doc;
    }

    void runCloseAll()
    {
        auto& commands = Gui::Application::Instance->commandManager();
        auto* command = commands.getCommandByName("Std_CloseAllWindows");
        ASSERT_NE(command, nullptr);
        ASSERT_TRUE(command->isActive());
        commands.runCommandByName("Std_CloseAllWindows");
    }

    void expectModified(const std::string& name, const char* objectName = "UnsavedFeature")
    {
        auto* doc = App::GetApplication().getDocument(name.c_str());
        ASSERT_NE(doc, nullptr) << name;
        auto* gui = Gui::Application::Instance->getDocument(doc);
        ASSERT_NE(gui, nullptr);
        EXPECT_TRUE(gui->isModified());
        EXPECT_NE(doc->getObject(objectName), nullptr);
    }

    App::Document* createSynchronousDocument(const char* prefix)
    {
        auto* doc = createDocument(prefix);
        if (doc) {
            // Exercise the supported legacy synchronous save branch, rather than
            // asynchronous save admission and its separate close continuation.
            doc->shutdownExecutionLane();
            EXPECT_EQ(doc->executionLane(), nullptr);
            modifyDocument(doc);
            // These witnesses serialize property content, without executable geometry.
            doc->purgeTouched();
            EXPECT_FALSE(doc->mustExecute());
        }
        return doc;
    }

    void saveBaseline(App::Document* doc)
    {
        ASSERT_NE(doc, nullptr);
        const auto path = directory.filePath(QString::fromUtf8(doc->getName()) + ".FCStd");
        ASSERT_TRUE(doc->saveAsWithOutcome(path.toUtf8().constData(), false).succeeded());
        ASSERT_FALSE(Gui::Application::Instance->getDocument(doc)->isModified());
    }

    App::Document* openOlderVersionDocument(const char* prefix)
    {
        auto* document = createSynchronousDocument(prefix);
        if (!document) {
            return nullptr;
        }
        const std::string name = document->getName();
        const auto source = directory.filePath(QString::fromStdString(name) + ".FCStd");
        const auto patched = directory.filePath(QString::fromStdString(name) + "-older.FCStd");
        if (!document->saveAsWithOutcome(source.toUtf8().constData(), false).succeeded()) {
            ADD_FAILURE() << "Could not save baseline document";
            return nullptr;
        }

        bool replaced = false;
        {
            zipios::ZipFile input(source.toStdString());
            zipios::ZipOutputStream output(patched.toStdString());
            for (const auto& entry : input.entries()) {
                const std::string entryName = entry->getName();
                std::unique_ptr<std::istream> stream(input.getInputStream(entry));
                std::ostringstream buffer;
                buffer << stream->rdbuf();
                std::string data = buffer.str();
                if (entryName == "Document.xml") {
                    const std::string marker = "ProgramVersion=\"";
                    const auto versionBegin = data.find(marker);
                    const auto versionEnd = versionBegin == std::string::npos
                        ? std::string::npos
                        : data.find('"', versionBegin + marker.size());
                    if (versionBegin != std::string::npos && versionEnd != std::string::npos) {
                        data.replace(
                            versionBegin + marker.size(),
                            versionEnd - versionBegin - marker.size(),
                            "0.21R1");
                        replaced = true;
                    }
                }
                output.putNextEntry(entryName);
                output.write(data.data(), static_cast<std::streamsize>(data.size()));
                output.closeEntry();
            }
            output.close();
        }
        if (!replaced) {
            ADD_FAILURE() << "Baseline document had no ProgramVersion";
            return nullptr;
        }
        if (!App::GetApplication().closeDocument(name.c_str())) {
            return nullptr;
        }

        App::DocumentInitFlags flags;
        flags.createView = false;
        auto* reopened = App::GetApplication().openDocument(patched.toUtf8().constData(), flags);
        if (!reopened) {
            return nullptr;
        }
        names.push_back(reopened->getName());
        reopened->shutdownExecutionLane();
        auto* gui = Gui::Application::Instance->getDocument(reopened);
        if (!gui) {
            return nullptr;
        }
        auto* view = new Gui::MDIView(gui, nullptr);
        window->addWindow(view);
        window->setActiveWindow(view);
        return reopened;
    }

    void clickSaveAsWarning(QMessageBox* box)
    {
        QAbstractButton* target = nullptr;
        for (auto* candidate : box->buttons()) {
            if (candidate->text().contains(QStringLiteral("Save As"))) {
                target = candidate;
                break;
            }
        }
        if (!target) {
            ADD_FAILURE() << "Older-version warning has no Save As button";
            box->reject();
            return;
        }
        target->click();
    }

    void clickPromptButton(QMessageBox* box, QMessageBox::StandardButton button)
    {
        auto* target = box->button(button);
        if (!target) {
            ADD_FAILURE() << "Save prompt does not offer the expected button";
            box->reject();
            return;
        }
        target->click();
    }

    [[nodiscard]] static auto shortenGuiSyncAdmissionTimeout(const long timeoutMs = 20)
    {
        auto preferences = App::GetApplication().GetParameterGroupByPath(
            "User parameter:BaseApp/Preferences/Document"
        );
        const long previous = preferences->GetInt("GuiSyncAdmissionTimeoutMs", 500);
        preferences->SetInt("GuiSyncAdmissionTimeoutMs", timeoutMs);
        return qScopeGuard([preferences, previous] {
            preferences->SetInt("GuiSyncAdmissionTimeoutMs", previous);
        });
    }

    static bool waitForLaneIdle(App::DocumentExecutionLane* lane)
    {
        if (!lane) {
            ADD_FAILURE() << "document execution lane is missing";
            return false;
        }
        struct IdleWait
        {
            QEventLoop loop;
            std::atomic_bool reached {false};
        };
        auto wait = std::make_shared<IdleWait>();
        QTimer::singleShot(tests::scaledTimeout(std::chrono::seconds(10)), &wait->loop, &QEventLoop::quit);
        try {
            const auto idle = lane->postToOwnerWhenIdle([wait] {
                QMetaObject::invokeMethod(
                    &wait->loop,
                    [wait] {
                        wait->reached.store(true, std::memory_order_release);
                        wait->loop.quit();
                    },
                    Qt::QueuedConnection
                );
            });
            static_cast<void>(idle);
            wait->loop.exec();
        }
        catch (const std::exception& error) {
            ADD_FAILURE() << "could not wait for the document execution lane: " << error.what();
            return false;
        }
        const bool laneIdle = wait->reached.load(std::memory_order_acquire);
        if (!laneIdle) {
            ADD_FAILURE() << "document execution lane did not become idle";
        }
        return laneIdle;
    }

    static bool waitForBlockerStarted(HeldRecomputeFeature* blocker)
    {
        struct BlockerWait
        {
            QEventLoop loop;
            std::atomic_bool started {false};
        };
        auto wait = std::make_shared<BlockerWait>();
        std::thread waiter([wait, blocker] {
            const bool started = blocker->waitUntilStarted(
                tests::scaledTimeout(std::chrono::seconds(5))
            );
            wait->started.store(started, std::memory_order_release);
            QMetaObject::invokeMethod(&wait->loop, [wait] { wait->loop.quit(); }, Qt::QueuedConnection);
        });
        wait->loop.exec();
        waiter.join();
        return wait->started.load(std::memory_order_acquire);
    }

    void expectNoOpenTransaction(App::Document& document, const char* context)
    {
        auto& application = App::GetApplication();
        EXPECT_EQ(application.getGlobalTransaction(), App::NullTransaction) << context;
        EXPECT_EQ(document.getBookedTransactionID(), App::NullTransaction) << context;
        EXPECT_FALSE(document.hasPendingTransaction()) << context;
    }

    void expectDocumentTransactionUsable(App::Document& document, App::DocumentObject* target)
    {
        ASSERT_NE(target, nullptr);
        auto& application = App::GetApplication();
        const int transactionId = document.openTransaction("After held recompute");
        ASSERT_NE(transactionId, App::NullTransaction);
        EXPECT_TRUE(application.transactionIsActive(transactionId));
        target->Label.setValue("after held recompute");
        ASSERT_TRUE(document.hasPendingTransaction());
        document.commitTransaction();
        EXPECT_FALSE(application.transactionIsActive(transactionId));
        EXPECT_EQ(application.getGlobalTransaction(), App::NullTransaction);
        EXPECT_EQ(document.getBookedTransactionID(), App::NullTransaction);
        EXPECT_FALSE(document.hasPendingTransaction());
        EXPECT_STREQ(target->Label.getValue(), "after held recompute");
    }

    // A document with a feature whose recompute stays held until the blocker is released.
    struct HeldDocument
    {
        HeldDocument() = default;
        HeldDocument(const HeldDocument&) = delete;
        HeldDocument& operator=(const HeldDocument&) = delete;

        ~HeldDocument()
        {
            if (blocker && !released) {
                blocker->release();
            }
            if (lane && !idle && App::GetApplication().getDocument(name.c_str())) {
                waitForLaneIdle(lane);
            }
        }

        // Let the held recompute finish and wait until the lane has run all queued work.
        [[nodiscard]] bool releaseAndWaitIdle()
        {
            blocker->release();
            released = true;
            idle = waitForLaneIdle(lane);
            return idle;
        }

        std::string name;
        App::Document* document {nullptr};
        App::DocumentObject* target {nullptr};
        HeldRecomputeFeature* blocker {nullptr};
        App::DocumentExecutionLane* lane {nullptr};
        Gui::Command* command {nullptr};
        std::shared_ptr<void> restoreTimeout;  // restores the admission timeout when destroyed
        bool released {false};
        bool idle {false};
    };

    // Counts the commit and abort signals of one document.
    struct CloseCounters
    {
        explicit CloseCounters(App::Document& document)
            : commitConnection(document.signalCommitTransaction.connect([this](const App::Document&) {
                ++commits;
            }))
            , abortConnection(document.signalAbortTransaction.connect([this](const App::Document&) {
                ++aborts;
            }))
        {}

        std::atomic<int> commits {0};
        std::atomic<int> aborts {0};
        fastsignals::scoped_connection commitConnection;
        fastsignals::scoped_connection abortConnection;
    };

    void startHeldDocument(HeldDocument& held, const char* prefix)
    {
        auto& application = App::GetApplication();
        held.document = createDocument(prefix);
        ASSERT_NE(held.document, nullptr);
        held.name = held.document->getName();
        if (const int existing = application.getGlobalTransaction();
            existing != App::NullTransaction) {
            ASSERT_TRUE(application.abortTransaction(existing));
        }
        held.target = held.document->addObject("App::FeatureTest", "TransactionTarget");
        ASSERT_NE(held.target, nullptr);
        held.target->Label.setValue("before");
        auto* blocker = new HeldRecomputeFeature;
        ASSERT_TRUE(held.document->addObject(blocker, "BlockingRecompute"));
        blocker->arm();
        held.blocker = blocker;
        auto* guiDocument = Gui::Application::Instance->getDocument(held.document);
        ASSERT_NE(guiDocument, nullptr);
        Gui::Application::Instance->setActiveDocument(guiDocument);
        ASSERT_EQ(Gui::Application::Instance->activeDocument(), guiDocument);
        held.lane = held.document->executionLane();
        ASSERT_NE(held.lane, nullptr);
        held.document->clearUndos();
        held.document->purgeTouched();
        // Make the GUI call give up quickly, so the busy lane is reached.
        auto guard = shortenGuiSyncAdmissionTimeout();
        held.restoreTimeout = std::make_shared<decltype(guard)>(std::move(guard));
        ASSERT_TRUE(waitForLaneIdle(held.lane));
    }

    // Open a command transaction, change the label and start the held recompute.
    void openCommandAndHoldRecompute(HeldDocument& held, const char* transactionName, int& opened)
    {
        held.command = Gui::Application::Instance->commandManager().getCommandByName("Std_Refresh");
        ASSERT_NE(held.command, nullptr);
        opened = held.command->openCommand(transactionName);
        ASSERT_NE(opened, App::NullTransaction);
        ASSERT_EQ(held.command->transactionID(), opened);
        held.target->Label.setValue("changed");
        held.blocker->touch();
        Gui::Command::updateActive();
        ASSERT_TRUE(waitForBlockerStarted(held.blocker));
    }

    // The close of \p id is queued: nothing is closed yet, the name stays registered.
    static void expectCloseQueued(HeldDocument& held, int id, const char* transactionName)
    {
        auto& application = App::GetApplication();
        EXPECT_TRUE(application.transactionIsActive(id));
        EXPECT_EQ(application.getTransactionName(id), transactionName);
        EXPECT_EQ(application.getGlobalTransaction(), App::NullTransaction);
        EXPECT_EQ(held.document->getBookedTransactionID(), id);
        EXPECT_TRUE(held.document->hasPendingTransaction());
    }

    static void expectTransactionClosed(HeldDocument& held, int id)
    {
        EXPECT_FALSE(App::GetApplication().transactionIsActive(id));
        EXPECT_EQ(App::GetApplication().getGlobalTransaction(), App::NullTransaction);
        EXPECT_EQ(held.document->getBookedTransactionID(), App::NullTransaction);
        EXPECT_FALSE(held.document->hasPendingTransaction());
    }

    void runHeldRecomputeCommand(const char* prefix, const char* commandName, bool withSelection)
    {
        HeldDocument held;
        startHeldDocument(held, prefix);
        ASSERT_NE(held.blocker, nullptr);
        auto& application = App::GetApplication();
        auto documentPreferences = application.GetParameterGroupByPath(
            "User parameter:BaseApp/Preferences/Document"
        );
        // The old preference must not bring the transaction back.
        const bool previousTransactionOnRecompute
            = documentPreferences->GetBool("TransactionOnRecompute", false);
        documentPreferences->SetBool("TransactionOnRecompute", true);
        const auto restoreTransactionOnRecompute = qScopeGuard([&] {
            documentPreferences->SetBool("TransactionOnRecompute", previousTransactionOnRecompute);
        });
        Gui::Selection().clearSelection();
        const auto clearSelection = qScopeGuard([] { Gui::Selection().clearSelection(); });
        held.blocker->touch();
        ASSERT_TRUE(held.document->mustExecute());
        if (withSelection) {
            ASSERT_TRUE(
                Gui::Selection().addSelection(held.document->getName(), held.blocker->getNameInDocument())
            );
        }
        expectNoOpenTransaction(*held.document, "before recompute command");
        auto& commandManager = Gui::Application::Instance->commandManager();
        if (std::string(commandName) == "Std_Refresh") {
            if (auto* existing = commandManager.getCommandByName(commandName)) {
                commandManager.removeCommand(existing);
                Gui::CreateDocCommands();
            }
        }
        auto* command = commandManager.getCommandByName(commandName);
        ASSERT_NE(command, nullptr);
        ASSERT_TRUE(command->isActive());
        command->invoke(0);
        ASSERT_TRUE(waitForBlockerStarted(held.blocker))
            << "recompute did not reach the held feature";
        expectNoOpenTransaction(*held.document, "after recompute command returned");
        ASSERT_TRUE(held.releaseAndWaitIdle());
        expectDocumentTransactionUsable(*held.document, held.target);
    }

    void runHeldRecomputeSave()
    {
        HeldDocument held;
        startHeldDocument(held, "HeldRecomputeSave");
        ASSERT_NE(held.blocker, nullptr);
        held.blocker->touch();
        ASSERT_TRUE(held.document->mustExecute());
        expectNoOpenTransaction(*held.document, "before immediate save");
        EXPECT_FALSE(Gui::prepareDocumentForImmediateSave(*held.document, false));
        ASSERT_TRUE(waitForBlockerStarted(held.blocker))
            << "save recompute did not reach the held feature";
        expectNoOpenTransaction(*held.document, "after immediate save returned");
        ASSERT_TRUE(held.releaseAndWaitIdle());
        expectDocumentTransactionUsable(*held.document, held.target);
    }

    Gui::MainWindow* window {nullptr};
    std::vector<std::string> names;
    ParameterGrp::handle preferences;
    ParameterGrp::handle documentPreferences;
    QTemporaryDir directory;
    bool wasVisible {false};
    bool confirmAll {false};
    bool disableVersionCheck {false};
};

TEST_F(CloseAllDocumentsTest, repromptsModifiedDocumentCreatedDuringSavePrompt)
{
    auto* original = createDocument("RepreflightOriginal");
    ASSERT_NE(original, nullptr);
    const std::string originalName = original->getName();
    modifyDocument(original);

    std::string createdName;
    SavePromptHandler prompt([&](int index, QMessageBox* box) {
        if (index == 1) {
            EXPECT_TRUE(box->text().contains(QString::fromStdString(originalName)));
            auto* created = createDocument("RepreflightCreated");
            if (created) {
                createdName = created->getName();
                modifyDocument(created);
            }
            clickPromptButton(box, QMessageBox::Discard);
            return;
        }
        if (index == 2) {
            EXPECT_TRUE(box->text().contains(QString::fromStdString(createdName)));
            clickPromptButton(box, QMessageBox::Cancel);
            return;
        }
        ADD_FAILURE() << "Unexpected extra save prompt " << index;
        box->reject();
    });

    runCloseAll();

    EXPECT_EQ(prompt.prompts, 2);
    ASSERT_FALSE(createdName.empty());
    ASSERT_EQ(App::GetApplication().getDocuments().size(), 2u);
    expectModified(originalName);
    expectModified(createdName);
}

TEST_F(CloseAllDocumentsTest, repromptsCleanDocumentModifiedDuringSavePrompt)
{
    auto* clean = createDocument("RepreflightClean");
    ASSERT_NE(clean, nullptr);
    auto* cleanGui = Gui::Application::Instance->getDocument(clean);
    ASSERT_NE(cleanGui, nullptr);
    cleanGui->setModified(false);
    ASSERT_FALSE(cleanGui->isModified());
    const std::string cleanName = clean->getName();
    modifyDocument(createDocument("RepreflightOther"));
    window->setActiveWindow(cleanGui->getActiveView());
    ASSERT_EQ(window->activeWindow()->getAppDocument(), clean);

    SavePromptHandler prompt([&](int index, QMessageBox* box) {
        if (index == 1) {
            modifyDocument(clean);
            clickPromptButton(box, QMessageBox::Discard);
            return;
        }
        if (index == 2) {
            EXPECT_TRUE(box->text().contains(QString::fromStdString(cleanName)));
            clickPromptButton(box, QMessageBox::Cancel);
            return;
        }
        ADD_FAILURE() << "Unexpected extra save prompt " << index;
        box->reject();
    });

    runCloseAll();

    EXPECT_EQ(prompt.prompts, 2);
    ASSERT_EQ(App::GetApplication().getDocuments().size(), 2u);
    expectModified(cleanName);
}

TEST_F(CloseAllDocumentsTest, repromptsDiscardedDocumentEditedDuringLaterSavePrompt)
{
    auto* first = createSynchronousDocument("RepreflightFirst");
    ASSERT_NE(first, nullptr);
    const std::string firstName = first->getName();
    auto* second = createSynchronousDocument("RepreflightSecond");
    ASSERT_NE(second, nullptr);
    window->setActiveWindow(Gui::Application::Instance->getDocument(first)->getActiveView());
    ASSERT_EQ(window->activeWindow()->getAppDocument(), first);

    SavePromptHandler prompt([&](int index, QMessageBox* box) {
        if (index == 1) {
            EXPECT_TRUE(box->text().contains(QString::fromStdString(firstName)));
            clickPromptButton(box, QMessageBox::Discard);
            return;
        }
        if (index == 2) {
            modifyDocument(first, "LaterEdit");
            clickPromptButton(box, QMessageBox::Discard);
            return;
        }
        if (index == 3) {
            EXPECT_TRUE(box->text().contains(QString::fromStdString(firstName)));
            clickPromptButton(box, QMessageBox::Discard);
            return;
        }
        ADD_FAILURE() << "Unexpected extra save prompt " << index;
        box->reject();
    });

    runCloseAll();

    EXPECT_EQ(prompt.prompts, 3);
    EXPECT_TRUE(App::GetApplication().getDocuments().empty());
}

TEST_F(CloseAllDocumentsTest, discardAllDoesNotAuthorizeDocumentCreatedDuringPrompt)
{
    modifyDocument(createDocument("RepreflightAllFirst"));
    modifyDocument(createDocument("RepreflightAllSecond"));
    ASSERT_EQ(App::GetApplication().getDocuments().size(), 2u);

    std::string createdName;
    SavePromptHandler prompt([&](int index, QMessageBox* box) {
        if (index == 1) {
            auto* applyToAll = box->findChild<QCheckBox*>();
            if (!applyToAll) {
                ADD_FAILURE() << "Save prompt has no apply-to-all checkbox";
                box->reject();
                return;
            }
            applyToAll->setChecked(true);
            auto* created = createDocument("RepreflightAllCreated");
            if (created) {
                createdName = created->getName();
                modifyDocument(created);
            }
            clickPromptButton(box, QMessageBox::Discard);
            return;
        }
        if (index == 2) {
            EXPECT_TRUE(box->text().contains(QString::fromStdString(createdName)));
            clickPromptButton(box, QMessageBox::Cancel);
            return;
        }
        ADD_FAILURE() << "Unexpected extra save prompt " << index;
        box->reject();
    });

    runCloseAll();

    EXPECT_EQ(prompt.prompts, 2);
    ASSERT_FALSE(createdName.empty());
    ASSERT_EQ(App::GetApplication().getDocuments().size(), 3u);
    for (const auto& name : names) {
        expectModified(name);
    }
}

TEST_F(CloseAllDocumentsTest, repromptsDocumentCreatedDuringSynchronousSave)
{
    auto* original = createSynchronousDocument("RepreflightSaved");
    ASSERT_NE(original, nullptr);
    const std::string originalName = original->getName();
    saveBaseline(original);
    // Property content keeps the legacy synchronous save free of recomputation.
    original->getObject("UnsavedFeature")->Label.setValue("edit saved by close");
    ASSERT_TRUE(Gui::Application::Instance->getDocument(original)->isModified());

    std::string createdName;
    SavePromptHandler prompt([&](int index, QMessageBox* box) {
        if (index == 1) {
            EXPECT_TRUE(box->text().contains(QString::fromStdString(originalName)));
            auto* created = createDocument("RepreflightSaveCreated");
            if (created) {
                createdName = created->getName();
                modifyDocument(created);
            }
            clickPromptButton(box, QMessageBox::Save);
            return;
        }
        if (index == 2) {
            EXPECT_TRUE(box->text().contains(QString::fromStdString(createdName)));
            clickPromptButton(box, QMessageBox::Cancel);
            return;
        }
        ADD_FAILURE() << "Unexpected extra save prompt " << index;
        box->reject();
    });

    runCloseAll();

    EXPECT_EQ(prompt.prompts, 2);
    ASSERT_FALSE(createdName.empty());
    ASSERT_EQ(App::GetApplication().getDocuments().size(), 2u);
    auto* saved = App::GetApplication().getDocument(originalName.c_str());
    ASSERT_NE(saved, nullptr);
    auto* savedGui = Gui::Application::Instance->getDocument(saved);
    ASSERT_NE(savedGui, nullptr);
    EXPECT_FALSE(savedGui->isModified());
    EXPECT_NE(saved->getObject("UnsavedFeature"), nullptr);
    expectModified(createdName);
}

TEST_F(CloseAllDocumentsTest, stableDocumentSetClosesAfterDiscard)
{
    auto* document = createDocument("RepreflightStable");
    ASSERT_NE(document, nullptr);
    modifyDocument(document);

    SavePromptHandler prompt([&](int index, QMessageBox* box) {
        EXPECT_EQ(index, 1);
        clickPromptButton(box, QMessageBox::Discard);
    });

    runCloseAll();

    EXPECT_EQ(prompt.prompts, 1);
    EXPECT_TRUE(App::GetApplication().getDocuments().empty());
}

TEST_F(CloseAllDocumentsTest, activeDocumentOrderHandlesEmptyAndAbsentDocuments)
{
    auto* active = createDocument("RepreflightOrderActive", false);
    auto* first = createDocument("RepreflightOrderFirst", false);
    auto* last = createDocument("RepreflightOrderLast", false);
    ASSERT_TRUE(active && first && last);

    std::vector<App::Document*> documents;
    Gui::detail::moveActiveDocumentToFront(documents, active);
    EXPECT_TRUE(documents.empty());

    documents = {first, last};
    Gui::detail::moveActiveDocumentToFront(documents, active);
    EXPECT_EQ(documents, (std::vector<App::Document*> {first, last}));

    documents = {first, active, last};
    Gui::detail::moveActiveDocumentToFront(documents, nullptr);
    EXPECT_EQ(documents, (std::vector<App::Document*> {first, active, last}));
    Gui::detail::moveActiveDocumentToFront(documents, active);
    EXPECT_EQ(documents, (std::vector<App::Document*> {active, first, last}));
    Gui::detail::moveActiveDocumentToFront(documents, active);
    EXPECT_EQ(documents, (std::vector<App::Document*> {active, first, last}));
}

TEST_F(CloseAllDocumentsTest, activeDocumentIsPromptedFirstWithStableRemainingOrder)
{
    ASSERT_NE(createSynchronousDocument("RepreflightPromptOrderA"), nullptr);
    ASSERT_NE(createSynchronousDocument("RepreflightPromptOrderB"), nullptr);
    ASSERT_NE(createSynchronousDocument("RepreflightPromptOrderC"), nullptr);
    const auto documents = App::Document::getDependentDocuments(
        App::GetApplication().getDocuments(), true);
    ASSERT_EQ(documents.size(), 3U);
    auto* active = documents[1];
    auto* guiDocument = Gui::Application::Instance->getDocument(active);
    ASSERT_NE(guiDocument, nullptr);
    window->setActiveWindow(guiDocument->getActiveView());
    ASSERT_EQ(window->activeWindow()->getAppDocument(), active);
    const std::vector<std::string> expected {
        active->getName(), documents[0]->getName(), documents[2]->getName()};

    SavePromptHandler prompt([&](int index, QMessageBox* box) {
        if (index < 1 || static_cast<std::size_t>(index) > expected.size()) {
            ADD_FAILURE() << "Unexpected save prompt";
            box->reject();
            return;
        }
        EXPECT_TRUE(box->text().contains(QString::fromStdString(expected[index - 1])));
        clickPromptButton(box, QMessageBox::Discard);
    });
    runCloseAll();

    EXPECT_EQ(prompt.prompts, 3);
    EXPECT_TRUE(App::GetApplication().getDocuments().empty());
}

TEST_F(CloseAllDocumentsTest, canonicalPathCheckRefusesUnavailableLiveDocument)
{
    auto* document = createSynchronousDocument("CanonicalPathAdmission");
    ASSERT_NE(document, nullptr);
    EXPECT_TRUE(Gui::Test::canonicalPathCheckForTesting());
    auto gate = App::propertyLinkLifetimeGate(document->collaborationService()).lock();
    ASSERT_TRUE(gate);
    {
        std::lock_guard lock(gate->mutex);
        gate->sealed = true;
    }
    const bool accepted = Gui::Test::canonicalPathCheckForTesting();
    {
        std::lock_guard lock(gate->mutex);
        gate->sealed = false;
        gate->changed.notify_all();
    }
    EXPECT_FALSE(accepted);
    EXPECT_TRUE(Gui::Test::canonicalPathCheckForTesting());
}

TEST_F(CloseAllDocumentsTest, canonicalPathWarningDoesNotHoldAdmissions)
{
    auto* first = createSynchronousDocument("CanonicalPathWarningFirst");
    auto* second = createSynchronousDocument("CanonicalPathWarningSecond");
    ASSERT_NE(first, nullptr);
    ASSERT_NE(second, nullptr);
    const auto path = directory.filePath("shared-path.FCStd");
    QFile file(path);
    ASSERT_TRUE(file.open(QIODevice::WriteOnly));
    file.close();
    const auto utf8Path = path.toUtf8();
    first->FileName.setValue(utf8Path.constData());
    second->FileName.setValue(utf8Path.constData());
    auto firstGate = App::propertyLinkLifetimeGate(first->collaborationService()).lock();
    auto secondGate = App::propertyLinkLifetimeGate(second->collaborationService()).lock();
    ASSERT_TRUE(firstGate);
    ASSERT_TRUE(secondGate);
    bool sawWarning = false;
    bool noAdmissions = false;
    QTimer timer;
    QObject::connect(&timer, &QTimer::timeout, [&] {
        auto* warning = qobject_cast<QMessageBox*>(QApplication::activeModalWidget());
        if (!warning) {
            return;
        }
        sawWarning = true;
        {
            std::scoped_lock lock(firstGate->mutex, secondGate->mutex);
            noAdmissions = firstGate->activeAccesses == 0 && secondGate->activeAccesses == 0;
        }
        warning->done(QMessageBox::Yes);
    });
    timer.start(0);
    EXPECT_TRUE(Gui::Test::canonicalPathCheckForTesting(first));
    timer.stop();
    EXPECT_TRUE(sawWarning);
    EXPECT_TRUE(noAdmissions);
}

TEST_F(CloseAllDocumentsTest, canonicalPathCheckDistinguishesUnsavedAndMissingFiles)
{
    auto* first = createSynchronousDocument("CanonicalPathUnsavedFirst");
    auto* second = createSynchronousDocument("CanonicalPathUnsavedSecond");
    ASSERT_NE(first, nullptr);
    ASSERT_NE(second, nullptr);

    int warnings = 0;
    QTimer timer;
    QObject::connect(&timer, &QTimer::timeout, [&] {
        if (auto* warning = qobject_cast<QMessageBox*>(QApplication::activeModalWidget())) {
            ++warnings;
            warning->done(QMessageBox::No);
        }
    });
    timer.start(0);
    EXPECT_TRUE(Gui::Test::canonicalPathCheckForTesting(first));
    EXPECT_EQ(warnings, 0);

    const auto firstPath = directory.filePath("missing-first.FCStd").toUtf8();
    const auto secondPath = directory.filePath("missing-second.FCStd").toUtf8();
    first->FileName.setValue(firstPath.constData());
    second->FileName.setValue(secondPath.constData());
    EXPECT_TRUE(Gui::Test::canonicalPathCheckForTesting(first));
    EXPECT_EQ(warnings, 0);

    const auto alias = directory.filePath("./missing-first.FCStd").toUtf8();
    second->FileName.setValue(alias.constData());
    EXPECT_FALSE(Gui::Test::canonicalPathCheckForTesting(first));
    EXPECT_EQ(warnings, 1);
    timer.stop();
}

namespace
{
SavePromptHandler makeCanonicalWarningPrompt(std::function<void(QMessageBox*)> onWarning)
{
    return SavePromptHandler({}, [onWarning = std::move(onWarning)](QDialog* dialog) {
        auto* box = qobject_cast<QMessageBox*>(dialog);
        if (!box || box->windowTitle() != QStringLiteral("Identical physical path")) {
            ADD_FAILURE() << "Unexpected modal dialog";
            dialog->reject();
            return;
        }
        onWarning(box);
    });
}
}  // namespace

TEST_F(CloseAllDocumentsTest, canonicalPathSaveSkipsUnavailableDocumentAfterWarning)
{
    auto* saved = createSynchronousDocument("CanonicalSaveTarget");
    auto* alias = createSynchronousDocument("CanonicalSaveAlias");
    auto* unique = createSynchronousDocument("CanonicalSaveUnique");
    auto* otherA = createSynchronousDocument("CanonicalSaveOtherA");
    auto* otherB = createSynchronousDocument("CanonicalSaveOtherB");
    ASSERT_NE(createSynchronousDocument("CanonicalSaveUnsavedA"), nullptr);
    ASSERT_NE(createSynchronousDocument("CanonicalSaveUnsavedB"), nullptr);
    ASSERT_NE(saved, nullptr);
    ASSERT_NE(alias, nullptr);
    ASSERT_NE(unique, nullptr);
    ASSERT_NE(otherA, nullptr);
    ASSERT_NE(otherB, nullptr);

    const std::string savedName = saved->getName();
    const std::string aliasName = alias->getName();
    const auto sharedPath = directory.filePath("canonical-save-shared.FCStd").toUtf8();
    ASSERT_TRUE(saved->saveAsWithOutcome(sharedPath.constData(), false).succeeded());
    alias->FileName.setValue(sharedPath.constData());
    saveBaseline(unique);
    const auto otherPath = directory.filePath("canonical-save-other.FCStd").toUtf8();
    otherA->FileName.setValue(otherPath.constData());
    otherB->FileName.setValue(otherPath.constData());

    saved->Label.setValue("Canonical Save Label");
    saved->getObject("UnsavedFeature")->Label.setValue("pending save edit");
    auto* savedGui = Gui::Application::Instance->getDocument(saved);
    ASSERT_NE(savedGui, nullptr);
    auto savedGate = App::propertyLinkLifetimeGate(saved->collaborationService()).lock();
    ASSERT_TRUE(savedGate);
    const auto setSealed = [&](bool sealed) {
        std::lock_guard lock(savedGate->mutex);
        savedGate->sealed = sealed;
        if (!sealed) {
            savedGate->changed.notify_all();
        }
    };
    const auto unseal = qScopeGuard([&] { setSealed(false); });

    int warnings = 0;
    auto prompt = makeCanonicalWarningPrompt([&](QMessageBox* box) {
        ++warnings;
        {
            std::lock_guard lock(savedGate->mutex);
            EXPECT_EQ(savedGate->activeAccesses, 0u);
        }
        if (warnings == 1) {
            EXPECT_TRUE(box->text().contains(
                QStringLiteral("Canonical Save Label (%1)").arg(QString::fromStdString(savedName))));
            EXPECT_TRUE(box->text().contains(QString::fromStdString(aliasName)));
            clickPromptButton(box, QMessageBox::No);
            return;
        }
        if (warnings == 2) {
            setSealed(true);
        }
        clickPromptButton(box, QMessageBox::Yes);
    });

    EXPECT_FALSE(savedGui->save());
    EXPECT_TRUE(savedGui->isModified());
    EXPECT_FALSE(savedGui->save());
    EXPECT_TRUE(savedGui->isModified());
    EXPECT_FALSE(savedGui->save());
    EXPECT_FALSE(Gui::Test::canonicalPathCheckForTesting(saved));
    setSealed(false);
    EXPECT_TRUE(savedGui->save());
    EXPECT_FALSE(savedGui->isModified());
    EXPECT_EQ(prompt.prompts, 0);
    EXPECT_EQ(warnings, 3);
}

TEST_F(CloseAllDocumentsTest, canonicalPathSaveAllSkipsUnavailableAndSavesSurvivorAfterWarning)
{
    auto* first = createSynchronousDocument("CanonicalAllFirst");
    auto* duplicate = createSynchronousDocument("CanonicalAllDuplicate");
    auto* survivor = createSynchronousDocument("CanonicalAllSurvivor");
    auto* partial = createDocument("CanonicalAllPartial");
    auto* temporary = createDocument("CanonicalAllTemp");
    ASSERT_NE(first, nullptr);
    ASSERT_NE(duplicate, nullptr);
    ASSERT_NE(survivor, nullptr);
    ASSERT_NE(partial, nullptr);
    ASSERT_NE(temporary, nullptr);

    const auto sharedPath = directory.filePath("canonical-all-shared.FCStd").toUtf8();
    ASSERT_TRUE(first->saveAsWithOutcome(sharedPath.constData(), false).succeeded());
    duplicate->FileName.setValue(sharedPath.constData());
    duplicate->setStatus(App::Document::PartialDoc, true);
    saveBaseline(survivor);
    partial->setStatus(App::Document::PartialDoc, true);
    temporary->setStatus(App::Document::TempDoc, true);
    for (int group = 0; group < 4; ++group) {
        auto* primary = createSynchronousDocument(("CanonicalAllGroup" + std::to_string(group) + "A").c_str());
        auto* peer = createSynchronousDocument(("CanonicalAllGroup" + std::to_string(group) + "B").c_str());
        ASSERT_NE(primary, nullptr);
        ASSERT_NE(peer, nullptr);
        const auto path = directory.filePath(QStringLiteral("canonical-all-group-%1.FCStd").arg(group)).toUtf8();
        ASSERT_TRUE(primary->saveAsWithOutcome(path.constData(), false).succeeded());
        peer->FileName.setValue(path.constData());
        peer->setStatus(App::Document::PartialDoc, true);
    }

    first->getObject("UnsavedFeature")->Label.setValue("blocked save all edit");
    survivor->getObject("UnsavedFeature")->Label.setValue("surviving save all edit");
    auto* firstGui = Gui::Application::Instance->getDocument(first);
    auto* survivorGui = Gui::Application::Instance->getDocument(survivor);
    ASSERT_NE(firstGui, nullptr);
    ASSERT_NE(survivorGui, nullptr);
    auto firstGate = App::propertyLinkLifetimeGate(first->collaborationService()).lock();
    ASSERT_TRUE(firstGate);
    const auto unseal = qScopeGuard([&] {
        std::lock_guard lock(firstGate->mutex);
        firstGate->sealed = false;
        firstGate->changed.notify_all();
    });

    int warnings = 0;
    auto prompt = makeCanonicalWarningPrompt([&](QMessageBox* box) {
        ++warnings;
        {
            std::lock_guard lock(firstGate->mutex);
            EXPECT_EQ(firstGate->activeAccesses, 0u);
        }
        if (warnings == 1) {
            EXPECT_TRUE(box->text().contains(QStringLiteral("Check report view for more…")));
            clickPromptButton(box, QMessageBox::No);
            return;
        }
        {
            std::lock_guard lock(firstGate->mutex);
            firstGate->sealed = true;
        }
        clickPromptButton(box, QMessageBox::Yes);
    });

    Gui::Document::saveAll();
    EXPECT_TRUE(firstGui->isModified());
    EXPECT_TRUE(survivorGui->isModified());
    Gui::Document::saveAll();
    EXPECT_TRUE(firstGui->isModified());
    EXPECT_FALSE(survivorGui->isModified());
    Gui::Document::saveAll();
    EXPECT_EQ(prompt.prompts, 0);
    EXPECT_EQ(warnings, 2);
}

TEST_F(CloseAllDocumentsTest, canonicalPathCloseAndReplacementDuringWarning)
{
    auto* unsavedA = createSynchronousDocument("CanonicalCloseUnsavedA");
    auto* unsavedB = createSynchronousDocument("CanonicalCloseUnsavedB");
    ASSERT_NE(unsavedA, nullptr);
    ASSERT_NE(unsavedB, nullptr);
    const std::string unsavedAName = unsavedA->getName();
    const std::string unsavedBName = unsavedB->getName();
    const auto savedUnsavedPath = directory.filePath("canonical-unsaved-a.FCStd");
    int fileDialogs = 0;
    {
        SavePromptHandler unsavedPrompt({}, [&](QDialog* dialog) {
            auto* file = qobject_cast<QFileDialog*>(dialog);
            if (!file) {
                ADD_FAILURE() << "Unexpected modal dialog";
                dialog->reject();
                return;
            }
            if (++fileDialogs == 1) {
                file->selectFile(savedUnsavedPath);
                dialog->accept();
                return;
            }
            dialog->reject();
        });
        Gui::Document::saveAll();
    }
    EXPECT_EQ(fileDialogs, 2);
    EXPECT_TRUE(QFileInfo::exists(savedUnsavedPath));
    ASSERT_TRUE(App::GetApplication().closeDocument(unsavedAName.c_str()));
    ASSERT_TRUE(App::GetApplication().closeDocument(unsavedBName.c_str()));

    auto* closing = createSynchronousDocument("CanonicalCloseTarget");
    auto* peer = createSynchronousDocument("CanonicalClosePeer");
    auto* survivor = createSynchronousDocument("CanonicalCloseSurvivor");
    ASSERT_NE(closing, nullptr);
    ASSERT_NE(peer, nullptr);
    ASSERT_NE(survivor, nullptr);
    const std::string closingName = closing->getName();
    const std::string peerName = peer->getName();
    const auto sharedPath = directory.filePath("canonical-close-shared.FCStd").toUtf8();
    ASSERT_TRUE(closing->saveAsWithOutcome(sharedPath.constData(), false).succeeded());
    peer->FileName.setValue(sharedPath.constData());
    peer->setStatus(App::Document::PartialDoc, true);
    saveBaseline(survivor);
    closing->getObject("UnsavedFeature")->Label.setValue("closing edit");
    survivor->getObject("UnsavedFeature")->Label.setValue("survivor edit");
    auto* survivorGui = Gui::Application::Instance->getDocument(survivor);
    ASSERT_NE(survivorGui, nullptr);
    auto closingGate = App::propertyLinkLifetimeGate(closing->collaborationService()).lock();
    ASSERT_TRUE(closingGate);

    App::Document* replacement = nullptr;
    int warnings = 0;
    auto prompt = makeCanonicalWarningPrompt([&](QMessageBox* box) {
        if (++warnings == 1) {
            {
                std::lock_guard lock(closingGate->mutex);
                EXPECT_EQ(closingGate->activeAccesses, 0u);
            }
            EXPECT_TRUE(App::GetApplication().closeDocument(closingName.c_str()));
            App::DocumentInitFlags flags;
            flags.createView = false;
            replacement = App::GetApplication().newDocument(closingName.c_str(), nullptr, flags);
            if (replacement) {
                replacement->shutdownExecutionLane();
                modifyDocument(replacement);
                replacement->purgeTouched();
                const auto replPath = directory.filePath("canonical-close-replacement.FCStd").toUtf8();
                EXPECT_TRUE(replacement->saveAsWithOutcome(replPath.constData(), false).succeeded());
                replacement->getObject("UnsavedFeature")->Label.setValue("replacement edit");
            }
            clickPromptButton(box, QMessageBox::Yes);
            return;
        }
        EXPECT_TRUE(App::GetApplication().closeDocument(peerName.c_str()));
        clickPromptButton(box, QMessageBox::Yes);
    });

    Gui::Document::saveAll();
    EXPECT_EQ(warnings, 1);
    EXPECT_FALSE(survivorGui->isModified());
    ASSERT_NE(replacement, nullptr);
    EXPECT_TRUE(Gui::Application::Instance->getDocument(replacement)->isModified());

    peer->setStatus(App::Document::PartialDoc, false);
    auto* peerOther = createSynchronousDocument("CanonicalClosePeerOther");
    ASSERT_NE(peerOther, nullptr);
    peerOther->FileName.setValue(sharedPath.constData());
    EXPECT_FALSE(Gui::Application::Instance->getDocument(peer)->save());
    EXPECT_EQ(warnings, 2);
    EXPECT_EQ(App::GetApplication().getDocument(peerName.c_str()), nullptr);
    EXPECT_EQ(prompt.prompts, 0);
}

TEST_F(CloseAllDocumentsTest, canonicalPathSaveClosesInitiatorBeforeDependencySaveFailure)
{
    auto* initiator = createSynchronousDocument("CanonicalClosedInitiatorSync");
    auto* dependency = createDocument("CanonicalClosedDependencySync");
    auto* peer = createSynchronousDocument("CanonicalClosedPeerSync");
    ASSERT_NE(initiator, nullptr);
    ASSERT_NE(dependency, nullptr);
    ASSERT_NE(peer, nullptr);

    modifyDocument(dependency);
    dependency->purgeTouched();
    saveBaseline(initiator);
    saveBaseline(dependency);
    addDependencyLink(initiator, dependency);
    dependency->shutdownExecutionLane();
    ASSERT_EQ(dependency->executionLane(), nullptr);
    initiator->purgeTouched();
    ASSERT_FALSE(initiator->mustExecute());

    const std::string initiatorName = initiator->getName();
    const std::string dependencyName = dependency->getName();
    const auto sharedPath = initiator->FileName.getStrValue();
    peer->FileName.setValue(sharedPath.c_str());

    const std::string dependencyPath = dependency->FileName.getStrValue();
    ASSERT_FALSE(dependencyPath.empty());
    const QString dependencyFilePath = QString::fromStdString(dependencyPath);
    const auto dependencyPermissions = QFile::permissions(dependencyFilePath);
    const auto restoreDependencyPermissions = qScopeGuard([dependencyFilePath, dependencyPermissions] {
        QFile::setPermissions(dependencyFilePath, dependencyPermissions);
    });
    ASSERT_TRUE(QFile::setPermissions(dependencyFilePath, QFileDevice::ReadOwner));
    dependency->getObject("UnsavedFeature")->Label.setValue("failing dependency edit");
    ASSERT_TRUE(Gui::Application::Instance->getDocument(dependency)->isModified());
    ASSERT_FALSE(dependency->mustExecute());

    const auto dependents = initiator->getDependentDocuments();
    ASSERT_FALSE(dependents.empty());
    ASSERT_EQ(dependents.front(), dependency);

    auto* initiatorGui = Gui::Application::Instance->getDocument(initiator);
    ASSERT_NE(initiatorGui, nullptr);

    int dependencyPrompts = 0;
    int canonicalWarnings = 0;
    int saveFailurePrompts = 0;
    SavePromptHandler prompt(
        [](int, QMessageBox*) { ADD_FAILURE() << "Unexpected save confirmation prompt"; },
        [&](QDialog* dialog) {
            auto* box = qobject_cast<QMessageBox*>(dialog);
            if (!box) {
                ADD_FAILURE() << "Unexpected modal dialog";
                dialog->reject();
                return;
            }
            if (box->windowTitle() == QStringLiteral("Save dependent files")) {
                ++dependencyPrompts;
                clickPromptButton(box, QMessageBox::Yes);
                return;
            }
            if (box->windowTitle() == QStringLiteral("Identical physical path")) {
                ++canonicalWarnings;
                EXPECT_TRUE(App::GetApplication().closeDocument(initiatorName.c_str()));
                clickPromptButton(box, QMessageBox::Yes);
                return;
            }
            if (box->windowTitle() == QStringLiteral("Could not save document")) {
                ++saveFailurePrompts;
                clickPromptButton(box, QMessageBox::No);
                return;
            }
            ADD_FAILURE() << "Unexpected modal dialog: " << box->windowTitle().toStdString();
            box->reject();
        }
    );

    EXPECT_FALSE(initiatorGui->save());
    EXPECT_EQ(dependencyPrompts, 1);
    EXPECT_EQ(canonicalWarnings, 1);
    EXPECT_EQ(saveFailurePrompts, 0);
    EXPECT_EQ(App::GetApplication().getDocument(initiatorName.c_str()), nullptr);
    ASSERT_EQ(App::GetApplication().getDocument(dependencyName.c_str()), dependency);
    EXPECT_TRUE(Gui::Application::Instance->getDocument(dependency)->isModified());
}

TEST_F(CloseAllDocumentsTest, canonicalPathSaveClosesInitiatorBeforeDependencyLaneFailure)
{
    auto* initiator = createSynchronousDocument("CanonicalClosedInitiatorLane");
    auto* dependency = createDocument("CanonicalClosedDependencyLane");
    auto* peer = createSynchronousDocument("CanonicalClosedPeerLane");
    ASSERT_NE(initiator, nullptr);
    ASSERT_NE(dependency, nullptr);
    ASSERT_NE(peer, nullptr);

    modifyDocument(dependency);
    dependency->purgeTouched();
    saveBaseline(initiator);
    saveBaseline(dependency);
    addDependencyLink(initiator, dependency);
    initiator->purgeTouched();
    ASSERT_FALSE(initiator->mustExecute());
    dependency->getObject("UnsavedFeature")->Label.setValue("lane dependency edit");
    ASSERT_TRUE(Gui::Application::Instance->getDocument(dependency)->isModified());
    ASSERT_FALSE(dependency->mustExecute());

    const std::string initiatorName = initiator->getName();
    const std::string dependencyName = dependency->getName();
    const auto sharedPath = initiator->FileName.getStrValue();
    peer->FileName.setValue(sharedPath.c_str());
    auto dependencyLane =
        App::DocumentExecutionLane::find(dependency->executionHandle().instanceId());
    ASSERT_NE(dependencyLane, nullptr);
    ASSERT_NE(dependency->executionLane(), nullptr);

    const auto dependents = initiator->getDependentDocuments();
    ASSERT_FALSE(dependents.empty());
    ASSERT_EQ(dependents.front(), dependency);

    auto* initiatorGui = Gui::Application::Instance->getDocument(initiator);
    ASSERT_NE(initiatorGui, nullptr);

    int dependencyPrompts = 0;
    int canonicalWarnings = 0;
    int saveFailurePrompts = 0;
    SavePromptHandler prompt(
        [](int, QMessageBox*) { ADD_FAILURE() << "Unexpected save confirmation prompt"; },
        [&](QDialog* dialog) {
            auto* box = qobject_cast<QMessageBox*>(dialog);
            if (!box) {
                ADD_FAILURE() << "Unexpected modal dialog";
                dialog->reject();
                return;
            }
            if (box->windowTitle() == QStringLiteral("Save dependent files")) {
                ++dependencyPrompts;
                clickPromptButton(box, QMessageBox::Yes);
                return;
            }
            if (box->windowTitle() == QStringLiteral("Identical physical path")) {
                ++canonicalWarnings;
                EXPECT_TRUE(App::GetApplication().closeDocument(initiatorName.c_str()));
                dependencyLane->requestShutdown("canonical dependency save failure");
                dependencyLane->joinThread();
                clickPromptButton(box, QMessageBox::Yes);
                return;
            }
            if (box->windowTitle() == QStringLiteral("Could not save document")) {
                ++saveFailurePrompts;
                clickPromptButton(box, QMessageBox::No);
                return;
            }
            ADD_FAILURE() << "Unexpected modal dialog: " << box->windowTitle().toStdString();
            box->reject();
        }
    );

    EXPECT_FALSE(initiatorGui->save());
    EXPECT_EQ(dependencyPrompts, 1);
    EXPECT_EQ(canonicalWarnings, 1);
    EXPECT_EQ(saveFailurePrompts, 0);
    EXPECT_EQ(App::GetApplication().getDocument(initiatorName.c_str()), nullptr);
    ASSERT_EQ(App::GetApplication().getDocument(dependencyName.c_str()), dependency);
    ASSERT_NE(dependency->executionLane(), nullptr);
    EXPECT_TRUE(dependency->executionLane()->shutdownRequested());
    EXPECT_TRUE(Gui::Application::Instance->getDocument(dependency)->isModified());
}

TEST_F(CloseAllDocumentsTest, canonicalPathSaveOffersSaveAsForDependencyLaneFailure)
{
    auto* initiator = createSynchronousDocument("CanonicalLiveInitiatorLane");
    auto* dependency = createDocument("CanonicalLiveDependencyLane");
    auto* peer = createSynchronousDocument("CanonicalLivePeerLane");
    ASSERT_NE(initiator, nullptr);
    ASSERT_NE(dependency, nullptr);
    ASSERT_NE(peer, nullptr);

    modifyDocument(dependency);
    dependency->purgeTouched();
    saveBaseline(initiator);
    saveBaseline(dependency);
    addDependencyLink(initiator, dependency);
    initiator->purgeTouched();
    ASSERT_FALSE(initiator->mustExecute());
    dependency->getObject("UnsavedFeature")->Label.setValue("live lane dependency edit");
    ASSERT_TRUE(Gui::Application::Instance->getDocument(dependency)->isModified());
    ASSERT_FALSE(dependency->mustExecute());

    const auto sharedPath = initiator->FileName.getStrValue();
    peer->FileName.setValue(sharedPath.c_str());
    auto dependencyLane =
        App::DocumentExecutionLane::find(dependency->executionHandle().instanceId());
    ASSERT_NE(dependencyLane, nullptr);
    dependencyLane->requestShutdown("canonical live lane failure");
    dependencyLane->joinThread();
    ASSERT_NE(dependency->executionLane(), nullptr);
    ASSERT_TRUE(dependency->executionLane()->shutdownRequested());

    auto initiatorGate =
        App::propertyLinkLifetimeGate(initiator->collaborationService()).lock();
    ASSERT_TRUE(initiatorGate);

    auto* initiatorGui = Gui::Application::Instance->getDocument(initiator);
    ASSERT_NE(initiatorGui, nullptr);

    const auto rescuedPath = directory.filePath("canonical-rescued.FCStd");
    int dependencyPrompts = 0;
    int canonicalWarnings = 0;
    int saveFailurePrompts = 0;
    int fileDialogs = 0;
    SavePromptHandler prompt(
        [](int, QMessageBox*) { ADD_FAILURE() << "Unexpected save confirmation prompt"; },
        [&](QDialog* dialog) {
            if (auto* file = qobject_cast<QFileDialog*>(dialog)) {
                ++fileDialogs;
                file->selectFile(rescuedPath);
                dialog->accept();
                return;
            }
            auto* box = qobject_cast<QMessageBox*>(dialog);
            if (!box) {
                ADD_FAILURE() << "Unexpected modal dialog";
                dialog->reject();
                return;
            }
            if (box->windowTitle() == QStringLiteral("Save dependent files")) {
                ++dependencyPrompts;
                clickPromptButton(box, QMessageBox::Yes);
                return;
            }
            if (box->windowTitle() == QStringLiteral("Identical physical path")) {
                ++canonicalWarnings;
                clickPromptButton(box, QMessageBox::Yes);
                return;
            }
            if (box->windowTitle() == QStringLiteral("Could not save document")) {
                ++saveFailurePrompts;
                {
                    std::lock_guard lock(initiatorGate->mutex);
                    EXPECT_EQ(initiatorGate->activeAccesses, 0u);
                }
                clickPromptButton(box, QMessageBox::Yes);
                return;
            }
            ADD_FAILURE() << "Unexpected modal dialog: " << box->windowTitle().toStdString();
            box->reject();
        }
    );

    EXPECT_TRUE(initiatorGui->save());
    EXPECT_EQ(dependencyPrompts, 1);
    EXPECT_EQ(canonicalWarnings, 1);
    EXPECT_EQ(saveFailurePrompts, 1);
    EXPECT_EQ(fileDialogs, 1);
    EXPECT_TRUE(QFileInfo::exists(rescuedPath));
    EXPECT_EQ(
        initiator->FileName.getStrValue(),
        std::string(rescuedPath.toUtf8().constData())
    );
    EXPECT_FALSE(initiatorGui->isModified());
    EXPECT_TRUE(Gui::Application::Instance->getDocument(dependency)->isModified());
}

TEST_F(CloseAllDocumentsTest, canonicalPathSaveReportsDependencyFileFailureToLiveInitiator)
{
    auto* initiator = createSynchronousDocument("CanonicalLiveInitiatorSync");
    auto* dependency = createDocument("CanonicalLiveDependencySync");
    auto* peer = createSynchronousDocument("CanonicalLivePeerSync");
    ASSERT_NE(initiator, nullptr);
    ASSERT_NE(dependency, nullptr);
    ASSERT_NE(peer, nullptr);

    modifyDocument(dependency);
    dependency->purgeTouched();
    saveBaseline(initiator);
    saveBaseline(dependency);
    addDependencyLink(initiator, dependency);
    dependency->shutdownExecutionLane();
    ASSERT_EQ(dependency->executionLane(), nullptr);
    initiator->purgeTouched();
    ASSERT_FALSE(initiator->mustExecute());

    const std::string initiatorName = initiator->getName();
    const auto sharedPath = initiator->FileName.getStrValue();
    peer->FileName.setValue(sharedPath.c_str());
    const std::string dependencyPath = dependency->FileName.getStrValue();
    ASSERT_FALSE(dependencyPath.empty());
    const QString dependencyFilePath = QString::fromStdString(dependencyPath);
    const auto dependencyPermissions = QFile::permissions(dependencyFilePath);
    const auto restoreDependencyPermissions = qScopeGuard([dependencyFilePath, dependencyPermissions] {
        QFile::setPermissions(dependencyFilePath, dependencyPermissions);
    });
    ASSERT_TRUE(QFile::setPermissions(dependencyFilePath, QFileDevice::ReadOwner));
    dependency->getObject("UnsavedFeature")->Label.setValue("live failing dependency edit");
    ASSERT_TRUE(Gui::Application::Instance->getDocument(dependency)->isModified());
    ASSERT_FALSE(dependency->mustExecute());

    const auto dependents = initiator->getDependentDocuments();
    ASSERT_FALSE(dependents.empty());
    ASSERT_EQ(dependents.front(), dependency);

    auto initiatorGate =
        App::propertyLinkLifetimeGate(initiator->collaborationService()).lock();
    ASSERT_TRUE(initiatorGate);
    auto* initiatorGui = Gui::Application::Instance->getDocument(initiator);
    ASSERT_NE(initiatorGui, nullptr);

    int dependencyPrompts = 0;
    int canonicalWarnings = 0;
    int saveFailurePrompts = 0;
    SavePromptHandler prompt(
        [](int, QMessageBox*) { ADD_FAILURE() << "Unexpected save confirmation prompt"; },
        [&](QDialog* dialog) {
            auto* box = qobject_cast<QMessageBox*>(dialog);
            if (!box) {
                ADD_FAILURE() << "Unexpected modal dialog";
                dialog->reject();
                return;
            }
            if (box->windowTitle() == QStringLiteral("Save dependent files")) {
                ++dependencyPrompts;
                clickPromptButton(box, QMessageBox::Yes);
                return;
            }
            if (box->windowTitle() == QStringLiteral("Identical physical path")) {
                ++canonicalWarnings;
                clickPromptButton(box, QMessageBox::Yes);
                return;
            }
            if (box->windowTitle() == QStringLiteral("Could not save document")) {
                ++saveFailurePrompts;
                {
                    std::lock_guard lock(initiatorGate->mutex);
                    EXPECT_EQ(initiatorGate->activeAccesses, 0u);
                }
                clickPromptButton(box, QMessageBox::No);
                return;
            }
            ADD_FAILURE() << "Unexpected modal dialog: " << box->windowTitle().toStdString();
            box->reject();
        }
    );

    EXPECT_FALSE(initiatorGui->save());
    EXPECT_EQ(dependencyPrompts, 1);
    EXPECT_EQ(canonicalWarnings, 1);
    EXPECT_EQ(saveFailurePrompts, 1);
    ASSERT_NE(App::GetApplication().getDocument(initiatorName.c_str()), nullptr);
    EXPECT_TRUE(initiatorGui->isModified());
    EXPECT_TRUE(Gui::Application::Instance->getDocument(dependency)->isModified());

    {
        std::lock_guard lock(initiatorGate->mutex);
        initiatorGate->sealed = true;
    }
    const int canonicalWarningsBeforeSeal = canonicalWarnings;
    const int saveFailurePromptsBeforeSeal = saveFailurePrompts;
    const int dependencyPromptsBeforeSeal = dependencyPrompts;
    EXPECT_FALSE(initiatorGui->save());
    EXPECT_EQ(canonicalWarnings, canonicalWarningsBeforeSeal);
    EXPECT_EQ(saveFailurePrompts, saveFailurePromptsBeforeSeal);
    EXPECT_EQ(dependencyPrompts, dependencyPromptsBeforeSeal);
    {
        std::lock_guard lock(initiatorGate->mutex);
        initiatorGate->sealed = false;
        initiatorGate->changed.notify_all();
    }
}

namespace
{
class SaveErrorCapture final: public Base::ILogger
{
public:
    SaveErrorCapture() { Base::Console().attachObserver(this); }
    ~SaveErrorCapture() override { Base::Console().detachObserver(this); }

    void sendLog(
        const std::string& /*notifiername*/,
        const std::string& msg,
        Base::LogStyle level,
        Base::IntendedRecipient /*recipient*/,
        Base::ContentType /*content*/) override
    {
        if (level == Base::LogStyle::Error || level == Base::LogStyle::Critical) {
            errors += msg;
        }
    }

    bool hasUnavailableReport(const std::string& docName) const
    {
        return errors.find("Cannot save document '" + docName + "' because it is no longer available")
            != std::string::npos;
    }

    std::string errors;
};

class ThrowingSaveLogger final: public Base::ILogger
{
public:
    explicit ThrowingSaveLogger(std::string marker)
        : marker(std::move(marker))
    {
        Base::Console().attachObserver(this);
    }
    ~ThrowingSaveLogger() override { Base::Console().detachObserver(this); }

    void sendLog(
        const std::string& /*notifiername*/,
        const std::string& msg,
        Base::LogStyle /*level*/,
        Base::IntendedRecipient /*recipient*/,
        Base::ContentType /*content*/) override
    {
        if (armed && msg.find(marker) != std::string::npos) {
            armed = false;
            throw Base::FileException("injected save observer failure");
        }
    }

    bool armed {true};

private:
    std::string marker;
};

void clickOlderVersionSave(QMessageBox* box)
{
    for (auto* candidate : box->buttons()) {
        if (box->buttonRole(candidate) == QMessageBox::AcceptRole) {
            candidate->click();
            return;
        }
    }
    ADD_FAILURE() << "Older-version warning has no Save button";
    box->reject();
}

void setGateSealed(const std::shared_ptr<App::Internal::CollaborationServiceLifetimeGate>& gate, bool sealed)
{
    std::lock_guard lock(gate->mutex);
    gate->sealed = sealed;
    if (!sealed) {
        gate->changed.notify_all();
    }
}
}  // namespace

TEST_F(CloseAllDocumentsTest, saveDependentQuestionRevalidatesSealedTargetsBeforeSave)
{
    auto* initiator = createSynchronousDocument("SaveDepSealedInit");
    auto* dependency = createSavedDependency("SaveDepSealedDep");
    ASSERT_NE(initiator, nullptr);
    ASSERT_NE(dependency, nullptr);
    saveBaseline(initiator);
    linkAndMakeSynchronous(initiator, dependency);
    initiator->getObject("UnsavedFeature")->Label.setValue("sealed init edit");
    dependency->getObject("UnsavedFeature")->Label.setValue("sealed dep edit");
    initiator->purgeTouched();
    dependency->purgeTouched();

    const std::string initiatorName = initiator->getName();
    const std::string depName = dependency->getName();
    auto* initiatorGui = Gui::Application::Instance->getDocument(initiator);
    auto* depGui = Gui::Application::Instance->getDocument(dependency);
    ASSERT_NE(initiatorGui, nullptr);
    ASSERT_NE(depGui, nullptr);

    auto initiatorGate = App::propertyLinkLifetimeGate(initiator->collaborationService()).lock();
    auto depGate = App::propertyLinkLifetimeGate(dependency->collaborationService()).lock();
    ASSERT_TRUE(initiatorGate);
    ASSERT_TRUE(depGate);
    const auto unsealBoth = qScopeGuard([&] {
        setGateSealed(depGate, false);
        setGateSealed(initiatorGate, false);
    });

    SaveErrorCapture errorLog;
    int depPrompts = 0;
    {
        SavePromptHandler prompt(
            [](int, QMessageBox*) { ADD_FAILURE() << "Unexpected save prompt"; },
            [&](QDialog* dialog) {
                auto* box = qobject_cast<QMessageBox*>(dialog);
                if (!box || box->windowTitle() != QStringLiteral("Save dependent files")) {
                    ADD_FAILURE() << "Unexpected modal dialog";
                    dialog->reject();
                    return;
                }
                ++depPrompts;
                {
                    std::lock_guard l1(initiatorGate->mutex);
                    EXPECT_EQ(initiatorGate->activeAccesses, 0u);
                }
                {
                    std::lock_guard l2(depGate->mutex);
                    EXPECT_EQ(depGate->activeAccesses, 0u);
                }
                if (depPrompts == 1) {
                    setGateSealed(depGate, true);
                }
                else if (depPrompts == 2) {
                    setGateSealed(initiatorGate, true);
                }
                clickPromptButton(box, depPrompts == 1 ? QMessageBox::Yes : QMessageBox::No);
            });

        EXPECT_FALSE(initiatorGui->save());
        EXPECT_TRUE(errorLog.hasUnavailableReport(depName)) << errorLog.errors;
        EXPECT_TRUE(initiatorGui->isModified());
        EXPECT_TRUE(depGui->isModified());
        setGateSealed(depGate, false);

        errorLog.errors.clear();
        EXPECT_FALSE(initiatorGui->save());
        EXPECT_TRUE(errorLog.hasUnavailableReport(initiatorName)) << errorLog.errors;
        EXPECT_TRUE(initiatorGui->isModified());
        EXPECT_TRUE(depGui->isModified());
        setGateSealed(initiatorGate, false);

        setGateSealed(depGate, true);
        EXPECT_FALSE(initiatorGui->save());
        setGateSealed(depGate, false);
    }
    EXPECT_EQ(depPrompts, 2);

    auto* older = openOlderVersionDocument("SaveOlderSealed");
    ASSERT_NE(older, nullptr);
    const std::string olderName = older->getName();
    auto* olderGui = Gui::Application::Instance->getDocument(older);
    ASSERT_NE(olderGui, nullptr);
    older->getObject("UnsavedFeature")->Label.setValue("older sealed edit");
    older->purgeTouched();
    auto olderGate = App::propertyLinkLifetimeGate(older->collaborationService()).lock();
    ASSERT_TRUE(olderGate);
    const auto unsealOlder = qScopeGuard([&] { setGateSealed(olderGate, false); });

    documentPreferences->SetBool("DisableVersionCheckOnSave", false);
    int olderWarnings = 0;
    int failurePrompts = 0;
    int fileDialogs = 0;
    {
        SavePromptHandler prompt(
            [](int, QMessageBox*) { ADD_FAILURE() << "Unexpected save prompt"; },
            [&](QDialog* dialog) {
                if (qobject_cast<QFileDialog*>(dialog)) {
                    ++fileDialogs;
                    dialog->reject();
                    return;
                }
                auto* box = qobject_cast<QMessageBox*>(dialog);
                if (!box) {
                    ADD_FAILURE() << "Unexpected modal dialog";
                    dialog->reject();
                    return;
                }
                {
                    std::lock_guard lock(olderGate->mutex);
                    EXPECT_EQ(olderGate->activeAccesses, 0u);
                }
                setGateSealed(olderGate, true);
                if (box->windowTitle() == QStringLiteral("File Created with Older FreeCAD Version")) {
                    if (++olderWarnings == 1) {
                        clickSaveAsWarning(box);
                    }
                    else {
                        clickOlderVersionSave(box);
                    }
                    return;
                }
                if (box->windowTitle() == QStringLiteral("Could not save document")) {
                    ++failurePrompts;
                    clickPromptButton(box, QMessageBox::Yes);
                    return;
                }
                ADD_FAILURE() << "Unexpected modal dialog: " << box->windowTitle().toStdString();
                box->reject();
            });

        errorLog.errors.clear();
        EXPECT_FALSE(olderGui->save());
        EXPECT_TRUE(errorLog.hasUnavailableReport(olderName)) << errorLog.errors;
        setGateSealed(olderGate, false);

        errorLog.errors.clear();
        EXPECT_FALSE(olderGui->save());
        EXPECT_TRUE(errorLog.hasUnavailableReport(olderName)) << errorLog.errors;
        setGateSealed(olderGate, false);

        documentPreferences->SetBool("DisableVersionCheckOnSave", true);
        const QString olderPath = QString::fromStdString(older->FileName.getStrValue());
        const auto perms = QFile::permissions(olderPath);
        const auto restorePerms = qScopeGuard([olderPath, perms] { QFile::setPermissions(olderPath, perms); });
        ASSERT_TRUE(QFile::setPermissions(olderPath, QFileDevice::ReadOwner));
        errorLog.errors.clear();
        EXPECT_FALSE(olderGui->save());
        EXPECT_TRUE(errorLog.hasUnavailableReport(olderName)) << errorLog.errors;
        setGateSealed(olderGate, false);
    }
    EXPECT_EQ(olderWarnings, 2);
    EXPECT_EQ(failurePrompts, 1);
    EXPECT_EQ(fileDialogs, 0);
    EXPECT_TRUE(olderGui->isModified());
}

TEST_F(CloseAllDocumentsTest, saveDependentQuestionYesSkipsClosedAndReplacedDependency)
{
    auto* initiator = createSynchronousDocument("SaveDepYesInit");
    auto* survivingDep = createSavedDependency("SaveDepYesSurvivor");
    auto* closingDep = createSavedDependency("SaveDepYesClosing");
    ASSERT_NE(initiator, nullptr);
    ASSERT_NE(survivingDep, nullptr);
    ASSERT_NE(closingDep, nullptr);
    saveBaseline(initiator);
    linkAndMakeSynchronous(initiator, survivingDep, "SurvivorLink");
    linkAndMakeSynchronous(initiator, closingDep, "ClosingLink");

    initiator->getObject("UnsavedFeature")->Label.setValue("init surviving edit");
    survivingDep->getObject("UnsavedFeature")->Label.setValue("survivor edit");
    closingDep->getObject("UnsavedFeature")->Label.setValue("closing edit");
    initiator->purgeTouched();
    survivingDep->purgeTouched();
    closingDep->purgeTouched();

    const auto dependents = initiator->getDependentDocuments();
    ASSERT_EQ(dependents.size(), 3u);
    ASSERT_EQ(dependents.back(), initiator);
    ASSERT_NE(std::find(dependents.begin(), dependents.end(), survivingDep), dependents.end());
    ASSERT_NE(std::find(dependents.begin(), dependents.end(), closingDep), dependents.end());

    const std::string closingName = closingDep->getName();
    auto* initiatorGui = Gui::Application::Instance->getDocument(initiator);
    auto* survivingGui = Gui::Application::Instance->getDocument(survivingDep);
    ASSERT_NE(initiatorGui, nullptr);
    ASSERT_NE(survivingGui, nullptr);

    auto initGate = App::propertyLinkLifetimeGate(initiator->collaborationService()).lock();
    auto survGate = App::propertyLinkLifetimeGate(survivingDep->collaborationService()).lock();
    auto closeGate = App::propertyLinkLifetimeGate(closingDep->collaborationService()).lock();
    ASSERT_TRUE(initGate && survGate && closeGate);

    std::vector<std::string> survivingSaves;
    std::vector<std::string> initiatorSaves;
    std::vector<std::string> replacementSaves;
    fastsignals::scoped_connection survConn = survivingDep->signalStartSave.connect(
        [&](const App::Document&, const std::string& p) { survivingSaves.push_back(p); });
    fastsignals::scoped_connection initConn = initiator->signalStartSave.connect(
        [&](const App::Document&, const std::string& p) { initiatorSaves.push_back(p); });
    fastsignals::scoped_connection replConn;

    App::Document* replacement = nullptr;
    SaveErrorCapture errorLog;
    int depPrompts = 0;
    {
        SavePromptHandler prompt(
            [](int, QMessageBox*) { ADD_FAILURE() << "Unexpected save prompt"; },
            [&](QDialog* dialog) {
                auto* box = qobject_cast<QMessageBox*>(dialog);
                if (!box || box->windowTitle() != QStringLiteral("Save dependent files")) {
                    ADD_FAILURE() << "Unexpected modal dialog";
                    dialog->reject();
                    return;
                }
                ++depPrompts;
                for (const auto& gate : {initGate, survGate, closeGate}) {
                    std::lock_guard lock(gate->mutex);
                    EXPECT_EQ(gate->activeAccesses, 0u);
                }
                EXPECT_TRUE(App::GetApplication().closeDocument(closingName.c_str()));
                App::DocumentInitFlags flags;
                flags.createView = false;
                replacement = App::GetApplication().newDocument(closingName.c_str(), nullptr, flags);
                if (replacement) {
                    replacement->shutdownExecutionLane();
                    modifyDocument(replacement);
                    replacement->purgeTouched();
                    const auto replPath = directory.filePath("save-dep-yes-repl.FCStd").toUtf8();
                    EXPECT_TRUE(replacement->saveAsWithOutcome(replPath.constData(), false).succeeded());
                    replacement->getObject("UnsavedFeature")->Label.setValue("replacement edit");
                    replConn = replacement->signalStartSave.connect(
                        [&](const App::Document&, const std::string& p) { replacementSaves.push_back(p); });
                }
                clickPromptButton(box, QMessageBox::Yes);
            });
        EXPECT_FALSE(initiatorGui->save());
    }

    EXPECT_EQ(depPrompts, 1);
    EXPECT_TRUE(errorLog.hasUnavailableReport(closingName)) << errorLog.errors;
    EXPECT_FALSE(survivingGui->isModified());
    EXPECT_FALSE(initiatorGui->isModified());
    EXPECT_EQ(survivingSaves.size(), 1u);
    EXPECT_EQ(initiatorSaves.size(), 1u);
    ASSERT_NE(replacement, nullptr);
    EXPECT_TRUE(Gui::Application::Instance->getDocument(replacement)->isModified());
    EXPECT_TRUE(replacementSaves.empty());
}

TEST_F(CloseAllDocumentsTest, saveDependentQuestionNoAndClosedInitiator)
{
    const auto makeReplacement = [&](const std::string& docName, const char* fileName) {
        App::DocumentInitFlags flags;
        flags.createView = false;
        auto* repl = App::GetApplication().newDocument(docName.c_str(), nullptr, flags);
        if (repl) {
            repl->shutdownExecutionLane();
            modifyDocument(repl);
            repl->purgeTouched();
            const auto path = directory.filePath(QString::fromLatin1(fileName)).toUtf8();
            EXPECT_TRUE(repl->saveAsWithOutcome(path.constData(), false).succeeded());
            repl->getObject("UnsavedFeature")->Label.setValue("replacement edit");
        }
        return repl;
    };

    // Answer No while dependency closes: only initiator saves, returns true with no error.
    {
        auto* initNo = createSynchronousDocument("SaveDepNoInit");
        auto* depNo = createSavedDependency("SaveDepNoDep");
        ASSERT_NE(initNo, nullptr);
        ASSERT_NE(depNo, nullptr);
        saveBaseline(initNo);
        linkAndMakeSynchronous(initNo, depNo);
        initNo->getObject("UnsavedFeature")->Label.setValue("no init edit");
        depNo->getObject("UnsavedFeature")->Label.setValue("no dep edit");
        initNo->purgeTouched();
        depNo->purgeTouched();

        const std::string depNoName = depNo->getName();
        auto* initNoGui = Gui::Application::Instance->getDocument(initNo);
        ASSERT_NE(initNoGui, nullptr);
        std::vector<std::string> initSaves;
        fastsignals::scoped_connection saveConn = initNo->signalStartSave.connect(
            [&](const App::Document&, const std::string& p) { initSaves.push_back(p); });
        SaveErrorCapture errorLog;
        int prompts = 0;
        SavePromptHandler prompt(
            [](int, QMessageBox*) { ADD_FAILURE() << "Unexpected save prompt"; },
            [&](QDialog* dialog) {
                auto* box = qobject_cast<QMessageBox*>(dialog);
                if (!box || box->windowTitle() != QStringLiteral("Save dependent files")) {
                    ADD_FAILURE() << "Unexpected modal dialog";
                    dialog->reject();
                    return;
                }
                ++prompts;
                EXPECT_TRUE(App::GetApplication().closeDocument(depNoName.c_str()));
                clickPromptButton(box, QMessageBox::No);
            });

        EXPECT_TRUE(initNoGui->save());
        EXPECT_EQ(prompts, 1);
        EXPECT_FALSE(initNoGui->isModified());
        EXPECT_EQ(initSaves.size(), 1u);
        EXPECT_EQ(App::GetApplication().getDocument(depNoName.c_str()), nullptr);
        EXPECT_EQ(errorLog.errors.find("Cannot save document"), std::string::npos) << errorLog.errors;
    }

    // Close initiator (with same-name replacement) during question for both No and Yes.
    for (const auto answer : {QMessageBox::No, QMessageBox::Yes}) {
        auto* initClosed = createSynchronousDocument(
            answer == QMessageBox::No ? "SaveClosedInitNo" : "SaveClosedInitYes");
        auto* depClosed = createSavedDependency(
            answer == QMessageBox::No ? "SaveClosedDepNo" : "SaveClosedDepYes");
        ASSERT_NE(initClosed, nullptr);
        ASSERT_NE(depClosed, nullptr);
        saveBaseline(initClosed);
        linkAndMakeSynchronous(initClosed, depClosed);
        initClosed->getObject("UnsavedFeature")->Label.setValue("closed init edit");
        depClosed->getObject("UnsavedFeature")->Label.setValue("untouched dep edit");
        initClosed->purgeTouched();
        depClosed->purgeTouched();

        const std::string initName = initClosed->getName();
        auto* initGui = Gui::Application::Instance->getDocument(initClosed);
        auto* depGui = Gui::Application::Instance->getDocument(depClosed);
        ASSERT_NE(initGui, nullptr);
        ASSERT_NE(depGui, nullptr);
        App::Document* replacement = nullptr;
        SaveErrorCapture errorLog;
        int prompts = 0;
        {
            SavePromptHandler prompt(
                [](int, QMessageBox*) { ADD_FAILURE() << "Unexpected save prompt"; },
                [&](QDialog* dialog) {
                    auto* box = qobject_cast<QMessageBox*>(dialog);
                    if (!box || box->windowTitle() != QStringLiteral("Save dependent files")) {
                        ADD_FAILURE() << "Unexpected modal dialog";
                        dialog->reject();
                        return;
                    }
                    ++prompts;
                    EXPECT_TRUE(App::GetApplication().closeDocument(initName.c_str()));
                    replacement = makeReplacement(
                        initName,
                        answer == QMessageBox::No ? "closed-init-no-repl.FCStd"
                                                  : "closed-init-yes-repl.FCStd");
                    clickPromptButton(box, answer);
                });
            EXPECT_FALSE(initGui->save());
        }
        EXPECT_EQ(prompts, 1);
        EXPECT_TRUE(errorLog.hasUnavailableReport(initName)) << errorLog.errors;
        EXPECT_TRUE(depGui->isModified());
        ASSERT_NE(replacement, nullptr);
        EXPECT_TRUE(Gui::Application::Instance->getDocument(replacement)->isModified());
    }

    // Close initiator during older-version warning (Save and Save As) and failure prompt.
    for (const bool clickSaveAs : {false, true}) {
        auto* older = openOlderVersionDocument(clickSaveAs ? "SaveOlderClosedAs" : "SaveOlderClosed");
        ASSERT_NE(older, nullptr);
        const std::string olderName = older->getName();
        auto* olderGui = Gui::Application::Instance->getDocument(older);
        ASSERT_NE(olderGui, nullptr);
        older->getObject("UnsavedFeature")->Label.setValue("older closed edit");
        older->purgeTouched();
        documentPreferences->SetBool("DisableVersionCheckOnSave", false);
        App::Document* replacement = nullptr;
        SaveErrorCapture errorLog;
        int fileDialogs = 0;
        {
            SavePromptHandler prompt(
                [](int, QMessageBox*) { ADD_FAILURE() << "Unexpected save prompt"; },
                [&](QDialog* dialog) {
                    if (qobject_cast<QFileDialog*>(dialog)) {
                        ++fileDialogs;
                        dialog->reject();
                        return;
                    }
                    auto* box = qobject_cast<QMessageBox*>(dialog);
                    if (!box || box->windowTitle() != QStringLiteral("File Created with Older FreeCAD Version")) {
                        ADD_FAILURE() << "Unexpected modal dialog";
                        dialog->reject();
                        return;
                    }
                    EXPECT_TRUE(App::GetApplication().closeDocument(olderName.c_str()));
                    replacement = makeReplacement(
                        olderName, clickSaveAs ? "older-closed-as-repl.FCStd" : "older-closed-save-repl.FCStd");
                    if (clickSaveAs) {
                        clickSaveAsWarning(box);
                    }
                    else {
                        clickOlderVersionSave(box);
                    }
                });
            EXPECT_FALSE(olderGui->save());
        }
        EXPECT_EQ(fileDialogs, 0);
        EXPECT_TRUE(errorLog.hasUnavailableReport(olderName)) << errorLog.errors;
        ASSERT_NE(replacement, nullptr);
        EXPECT_TRUE(Gui::Application::Instance->getDocument(replacement)->isModified());
    }

    {
        documentPreferences->SetBool("DisableVersionCheckOnSave", true);
        auto* failing = createSynchronousDocument("SaveFailureClosedInit");
        ASSERT_NE(failing, nullptr);
        saveBaseline(failing);
        const std::string failingName = failing->getName();
        const QString failingPath = QString::fromStdString(failing->FileName.getStrValue());
        const auto perms = QFile::permissions(failingPath);
        const auto restorePerms = qScopeGuard([failingPath, perms] { QFile::setPermissions(failingPath, perms); });
        ASSERT_TRUE(QFile::setPermissions(failingPath, QFileDevice::ReadOwner));
        failing->getObject("UnsavedFeature")->Label.setValue("failing closed edit");
        failing->purgeTouched();
        auto* failingGui = Gui::Application::Instance->getDocument(failing);
        ASSERT_NE(failingGui, nullptr);
        App::Document* replacement = nullptr;
        SaveErrorCapture errorLog;
        int fileDialogs = 0;
        {
            SavePromptHandler prompt(
                [](int, QMessageBox*) { ADD_FAILURE() << "Unexpected save prompt"; },
                [&](QDialog* dialog) {
                    if (qobject_cast<QFileDialog*>(dialog)) {
                        ++fileDialogs;
                        dialog->reject();
                        return;
                    }
                    auto* box = qobject_cast<QMessageBox*>(dialog);
                    if (!box || box->windowTitle() != QStringLiteral("Could not save document")) {
                        ADD_FAILURE() << "Unexpected modal dialog";
                        dialog->reject();
                        return;
                    }
                    EXPECT_TRUE(App::GetApplication().closeDocument(failingName.c_str()));
                    replacement = makeReplacement(failingName, "failure-closed-repl.FCStd");
                    clickPromptButton(box, QMessageBox::Yes);
                });
            EXPECT_FALSE(failingGui->save());
        }
        EXPECT_EQ(fileDialogs, 0);
        EXPECT_TRUE(errorLog.hasUnavailableReport(failingName)) << errorLog.errors;
        ASSERT_NE(replacement, nullptr);
        EXPECT_TRUE(Gui::Application::Instance->getDocument(replacement)->isModified());
    }
}

TEST_F(CloseAllDocumentsTest, saveAllCyclicPromptRevalidatesClosedAndReplacedDocument)
{
    auto* closing = createSavedDependency("SaveAllCyclicClosing");
    auto* peer = createSavedDependency("SaveAllCyclicPeer");
    auto* survivor = createSavedDependency("SaveAllCyclicSurvivor");
    auto* partial = createSavedDependency("SaveAllCyclicPartial");
    auto* temporary = createSavedDependency("SaveAllCyclicTemporary");
    ASSERT_NE(closing, nullptr);
    ASSERT_NE(peer, nullptr);
    ASSERT_NE(survivor, nullptr);
    ASSERT_NE(partial, nullptr);
    ASSERT_NE(temporary, nullptr);
    partial->setStatus(App::Document::PartialDoc, true);
    temporary->setStatus(App::Document::TempDoc, true);
    survivor->shutdownExecutionLane();
    ASSERT_EQ(survivor->executionLane(), nullptr);
    linkAndMakeSynchronous(closing, peer, "CycleForward");
    linkAndMakeSynchronous(peer, closing, "CycleBackward");
    closing->getObject("UnsavedFeature")->Label.setValue("closing cyclic edit");
    peer->getObject("UnsavedFeature")->Label.setValue("peer cyclic edit");
    survivor->getObject("UnsavedFeature")->Label.setValue("survivor cyclic edit");
    closing->purgeTouched();
    peer->purgeTouched();
    survivor->purgeTouched();

    const std::string closingName = closing->getName();
    auto* peerGui = Gui::Application::Instance->getDocument(peer);
    auto* survivorGui = Gui::Application::Instance->getDocument(survivor);
    ASSERT_NE(peerGui, nullptr);
    ASSERT_NE(survivorGui, nullptr);
    auto closingGate = App::propertyLinkLifetimeGate(closing->collaborationService()).lock();
    auto peerGate = App::propertyLinkLifetimeGate(peer->collaborationService()).lock();
    auto survivorGate = App::propertyLinkLifetimeGate(survivor->collaborationService()).lock();
    ASSERT_TRUE(closingGate && peerGate && survivorGate);

    App::Document* replacement = nullptr;
    SaveErrorCapture errorLog;
    int cyclicPrompts = 0;
    {
        SavePromptHandler prompt(
            [](int, QMessageBox*) { ADD_FAILURE() << "Unexpected save confirmation prompt"; },
            [&](QDialog* dialog) {
                auto* box = qobject_cast<QMessageBox*>(dialog);
                if (!box || box->windowTitle() != QStringLiteral("Failed to save document")
                    || !box->text().contains(QStringLiteral("cyclic dependencies"))) {
                    ADD_FAILURE() << "Unexpected modal dialog: "
                                  << (box ? box->windowTitle().toStdString() : "");
                    dialog->reject();
                    return;
                }
                ++cyclicPrompts;
                for (const auto& gate : {closingGate, peerGate, survivorGate}) {
                    std::lock_guard lock(gate->mutex);
                    EXPECT_EQ(gate->activeAccesses, 0u);
                }
                EXPECT_TRUE(App::GetApplication().closeDocument(closingName.c_str()));
                App::DocumentInitFlags flags;
                flags.createView = false;
                replacement = App::GetApplication().newDocument(
                    closingName.c_str(),
                    nullptr,
                    flags
                );
                if (replacement) {
                    replacement->shutdownExecutionLane();
                    modifyDocument(replacement);
                    replacement->purgeTouched();
                    const auto replPath =
                        directory.filePath("save-all-cyclic-replacement.FCStd").toUtf8();
                    EXPECT_TRUE(
                        replacement->saveAsWithOutcome(replPath.constData(), false).succeeded()
                    );
                    replacement->getObject("UnsavedFeature")->Label.setValue(
                        "replacement cyclic edit"
                    );
                }
                clickPromptButton(box, QMessageBox::Yes);
            });

        Gui::Document::saveAll();
    }

    EXPECT_EQ(cyclicPrompts, 1);
    EXPECT_FALSE(peerGui->isModified()) << errorLog.errors;
    EXPECT_FALSE(survivorGui->isModified()) << errorLog.errors;
    ASSERT_NE(replacement, nullptr);
    EXPECT_TRUE(Gui::Application::Instance->getDocument(replacement)->isModified());
    EXPECT_NE(
        errorLog.errors.find(
            "Save All did not write document '" + closingName + "' because it is no longer available"
        ),
        std::string::npos
    )
        << errorLog.errors;

    // Declining the cyclic-dependency question still leaves every document untouched.
    auto* declinedA = createSavedDependency("SaveAllCyclicDeclinedA");
    auto* declinedB = createSavedDependency("SaveAllCyclicDeclinedB");
    ASSERT_NE(declinedA, nullptr);
    ASSERT_NE(declinedB, nullptr);
    linkAndMakeSynchronous(declinedA, declinedB, "DeclinedForward");
    linkAndMakeSynchronous(declinedB, declinedA, "DeclinedBackward");
    declinedA->getObject("UnsavedFeature")->Label.setValue("declined a edit");
    declinedB->getObject("UnsavedFeature")->Label.setValue("declined b edit");
    declinedA->purgeTouched();
    declinedB->purgeTouched();
    auto* declinedAGui = Gui::Application::Instance->getDocument(declinedA);
    auto* declinedBGui = Gui::Application::Instance->getDocument(declinedB);
    ASSERT_NE(declinedAGui, nullptr);
    ASSERT_NE(declinedBGui, nullptr);
    int declinedPrompts = 0;
    {
        SavePromptHandler prompt(
            [](int, QMessageBox*) { ADD_FAILURE() << "Unexpected save confirmation prompt"; },
            [&](QDialog* dialog) {
                auto* box = qobject_cast<QMessageBox*>(dialog);
                if (!box || box->windowTitle() != QStringLiteral("Failed to save document")) {
                    ADD_FAILURE() << "Unexpected modal dialog";
                    dialog->reject();
                    return;
                }
                ++declinedPrompts;
                clickPromptButton(box, QMessageBox::No);
            });
        Gui::Document::saveAll();
    }
    EXPECT_EQ(declinedPrompts, 1);
    EXPECT_TRUE(declinedAGui->isModified());
    EXPECT_TRUE(declinedBGui->isModified());
}

TEST_F(CloseAllDocumentsTest, saveAllCyclicRejectsUnavailableDocumentBeforePrompt)
{
    auto* first = createSavedDependency("SaveAllCyclicSealedFirst");
    auto* second = createSavedDependency("SaveAllCyclicSealedSecond");
    auto* unavailable = createSavedDependency("SaveAllCyclicSealedUnavailable");
    ASSERT_NE(first, nullptr);
    ASSERT_NE(second, nullptr);
    ASSERT_NE(unavailable, nullptr);
    linkAndMakeSynchronous(first, second, "SealedForward");
    linkAndMakeSynchronous(second, first, "SealedBackward");
    first->getObject("UnsavedFeature")->Label.setValue("sealed first edit");
    second->getObject("UnsavedFeature")->Label.setValue("sealed second edit");
    first->purgeTouched();
    second->purgeTouched();

    auto* firstGui = Gui::Application::Instance->getDocument(first);
    auto* secondGui = Gui::Application::Instance->getDocument(second);
    ASSERT_NE(firstGui, nullptr);
    ASSERT_NE(secondGui, nullptr);
    auto unavailableGate =
        App::propertyLinkLifetimeGate(unavailable->collaborationService()).lock();
    ASSERT_TRUE(unavailableGate);
    setGateSealed(unavailableGate, true);
    const auto unseal = qScopeGuard([&] { setGateSealed(unavailableGate, false); });

    int dialogs = 0;
    {
        SavePromptHandler prompt(
            [](int, QMessageBox*) { ADD_FAILURE() << "Unexpected save confirmation prompt"; },
            [&](QDialog* dialog) {
                ++dialogs;
                ADD_FAILURE() << "Unexpected modal dialog";
                dialog->reject();
            });
        Gui::Document::saveAll();
    }

    EXPECT_EQ(dialogs, 0);
    EXPECT_TRUE(firstGui->isModified());
    EXPECT_TRUE(secondGui->isModified());
}

TEST_F(CloseAllDocumentsTest, saveAllChooserRevalidatesClosedAndReplacedDependency)
{
    auto* pending = createDocument("SaveAllChooserA0Pending");
    auto* unsaved = createSynchronousDocument("SaveAllChooserClosing");
    auto* before = createSynchronousDocument("SaveAllChooserAlpha");
    auto* after = createSynchronousDocument("SaveAllChooserZulu");
    ASSERT_NE(pending, nullptr);
    ASSERT_NE(unsaved, nullptr);
    ASSERT_NE(before, nullptr);
    ASSERT_NE(after, nullptr);
    modifyDocument(pending);
    pending->Label.setValue("pending-backup.FCBak");
    ASSERT_NE(pending->executionLane(), nullptr);
    saveBaseline(before);
    saveBaseline(after);
    unsaved->getObject("UnsavedFeature")->Label.setValue("unsaved chooser edit");
    before->getObject("UnsavedFeature")->Label.setValue("before chooser edit");
    after->getObject("UnsavedFeature")->Label.setValue("after chooser edit");
    pending->purgeTouched();
    unsaved->purgeTouched();
    before->purgeTouched();
    after->purgeTouched();

    const std::string unsavedName = unsaved->getName();
    auto* beforeGui = Gui::Application::Instance->getDocument(before);
    auto* afterGui = Gui::Application::Instance->getDocument(after);
    ASSERT_NE(beforeGui, nullptr);
    ASSERT_NE(afterGui, nullptr);
    auto beforeGate = App::propertyLinkLifetimeGate(before->collaborationService()).lock();
    auto afterGate = App::propertyLinkLifetimeGate(after->collaborationService()).lock();
    ASSERT_TRUE(beforeGate && afterGate);

    App::Document* replacement = nullptr;
    SaveErrorCapture errorLog;
    int fileDialogs = 0;
    const QString pendingPath = directory.filePath("save-all-pending.FCStd");
    {
        SavePromptHandler prompt(
            [](int, QMessageBox*) { ADD_FAILURE() << "Unexpected save confirmation prompt"; },
            [&](QDialog* dialog) {
                auto* file = qobject_cast<QFileDialog*>(dialog);
                if (!file) {
                    ADD_FAILURE() << "Expected Save As file dialog";
                    dialog->reject();
                    return;
                }
                ++fileDialogs;
                if (fileDialogs == 1) {
                    EXPECT_EQ(
                        QFileInfo(file->selectedFiles().value(0)).fileName(),
                        QStringLiteral("pending-backup.FCStd")
                    );
                    file->selectFile(pendingPath);
                    dialog->accept();
                    return;
                }
                for (const auto& gate : {beforeGate, afterGate}) {
                    std::lock_guard lock(gate->mutex);
                    EXPECT_EQ(gate->activeAccesses, 0u);
                }
                EXPECT_TRUE(App::GetApplication().closeDocument(unsavedName.c_str()));
                App::DocumentInitFlags flags;
                flags.createView = false;
                replacement = App::GetApplication().newDocument(
                    unsavedName.c_str(),
                    nullptr,
                    flags
                );
                if (replacement) {
                    replacement->shutdownExecutionLane();
                    modifyDocument(replacement);
                    replacement->purgeTouched();
                    const auto replPath =
                        directory.filePath("save-all-chooser-replacement.FCStd").toUtf8();
                    EXPECT_TRUE(
                        replacement->saveAsWithOutcome(replPath.constData(), false).succeeded()
                    );
                    replacement->getObject("UnsavedFeature")->Label.setValue(
                        "replacement chooser edit"
                    );
                }
                file->selectFile(directory.filePath("save-all-chooser-original.FCStd"));
                dialog->accept();
            });

        Gui::Document::saveAll();
    }

    EXPECT_EQ(fileDialogs, 2);
    ASSERT_TRUE(waitForLaneIdle(pending->executionLane()));
    EXPECT_TRUE(QFileInfo::exists(pendingPath));
    EXPECT_FALSE(Gui::Application::Instance->getDocument(pending)->isModified());
    EXPECT_FALSE(beforeGui->isModified()) << errorLog.errors;
    EXPECT_FALSE(afterGui->isModified()) << errorLog.errors;
    ASSERT_NE(replacement, nullptr);
    EXPECT_TRUE(Gui::Application::Instance->getDocument(replacement)->isModified());
    EXPECT_NE(errorLog.errors.find(unsavedName), std::string::npos) << errorLog.errors;
}

TEST_F(CloseAllDocumentsTest, saveAsChooserRevalidatesClosedAndReplacedInitiator)
{
    auto* closing = createSynchronousDocument("SaveAsChooserClosing");
    ASSERT_NE(closing, nullptr);
    const std::string closingName = closing->getName();
    auto* closingGui = Gui::Application::Instance->getDocument(closing);
    ASSERT_NE(closingGui, nullptr);

    App::Document* replacement = nullptr;
    SaveErrorCapture errorLog;
    const auto chosenPath = directory.filePath("save-as-chooser-original.FCStd");
    int fileDialogs = 0;
    bool saved = true;
    {
        SavePromptHandler prompt(
            [](int, QMessageBox*) { ADD_FAILURE() << "Unexpected save confirmation prompt"; },
            [&](QDialog* dialog) {
                auto* file = qobject_cast<QFileDialog*>(dialog);
                if (!file) {
                    ADD_FAILURE() << "Expected Save As file dialog";
                    dialog->reject();
                    return;
                }
                ++fileDialogs;
                EXPECT_TRUE(App::GetApplication().closeDocument(closingName.c_str()));
                App::DocumentInitFlags flags;
                flags.createView = false;
                replacement = App::GetApplication().newDocument(
                    closingName.c_str(),
                    nullptr,
                    flags
                );
                if (replacement) {
                    replacement->shutdownExecutionLane();
                    modifyDocument(replacement);
                    replacement->purgeTouched();
                    const auto replPath =
                        directory.filePath("save-as-chooser-replacement.FCStd").toUtf8();
                    EXPECT_TRUE(
                        replacement->saveAsWithOutcome(replPath.constData(), false).succeeded()
                    );
                    replacement->getObject("UnsavedFeature")->Label.setValue(
                        "replacement save-as edit"
                    );
                }
                file->selectFile(chosenPath);
                dialog->accept();
            });

        saved = closingGui->saveAs();
    }

    EXPECT_FALSE(saved);
    EXPECT_EQ(fileDialogs, 1);
    EXPECT_FALSE(QFileInfo::exists(chosenPath));
    ASSERT_NE(replacement, nullptr);
    EXPECT_TRUE(Gui::Application::Instance->getDocument(replacement)->isModified());
    EXPECT_NE(
        errorLog.errors.find(
            "Cannot save document '" + closingName + "' because it is no longer available"
        ),
        std::string::npos
    )
        << errorLog.errors;
}

TEST_F(CloseAllDocumentsTest, saveFailurePromptDismissalAbortsSave)
{
    auto* document = createSynchronousDocument("SaveFailureCancelled");
    ASSERT_NE(document, nullptr);
    saveBaseline(document);
    const QString path = QString::fromStdString(document->FileName.getStrValue());
    const auto permissions = QFile::permissions(path);
    const auto restorePermissions = qScopeGuard(
        [path, permissions] { QFile::setPermissions(path, permissions); }
    );
    ASSERT_TRUE(QFile::setPermissions(path, QFileDevice::ReadOwner));
    document->getObject("UnsavedFeature")->Label.setValue("cancelled failure edit");
    document->purgeTouched();
    auto* documentGui = Gui::Application::Instance->getDocument(document);
    ASSERT_NE(documentGui, nullptr);

    int failurePrompts = 0;
    {
        SavePromptHandler prompt(
            [](int, QMessageBox*) { ADD_FAILURE() << "Unexpected save prompt"; },
            [&](QDialog* dialog) {
                auto* box = qobject_cast<QMessageBox*>(dialog);
                if (!box || box->windowTitle() != QStringLiteral("Could not save document")) {
                    ADD_FAILURE() << "Unexpected modal dialog";
                    dialog->reject();
                    return;
                }
                ++failurePrompts;
                dialog->reject();
            });
        EXPECT_FALSE(documentGui->save());
    }
    EXPECT_EQ(failurePrompts, 1);
    EXPECT_TRUE(documentGui->isModified());
}

TEST_F(CloseAllDocumentsTest, saveAsReportsObserverFileExceptionToLiveTarget)
{
    auto* closing = createSynchronousDocument("SaveAsObserverExceptionClosing");
    ASSERT_NE(closing, nullptr);
    const std::string closingName = closing->getName();
    auto* closingGui = Gui::Application::Instance->getDocument(closing);
    ASSERT_NE(closingGui, nullptr);

    App::Document* replacement = nullptr;
    ThrowingSaveLogger throwing(
        "Cannot save document '" + closingName + "' because it is no longer available"
    );
    const auto chosenPath = directory.filePath("save-as-observer-exception.FCStd");
    int fileDialogs = 0;
    int failurePrompts = 0;
    bool saved = true;
    {
        SavePromptHandler prompt(
            [](int, QMessageBox*) { ADD_FAILURE() << "Unexpected save prompt"; },
            [&](QDialog* dialog) {
                if (auto* file = qobject_cast<QFileDialog*>(dialog)) {
                    ++fileDialogs;
                    EXPECT_TRUE(App::GetApplication().closeDocument(closingName.c_str()));
                    App::DocumentInitFlags flags;
                    flags.createView = false;
                    replacement = App::GetApplication().newDocument(
                        closingName.c_str(),
                        nullptr,
                        flags
                    );
                    if (replacement) {
                        replacement->shutdownExecutionLane();
                        modifyDocument(replacement);
                        replacement->purgeTouched();
                        const auto replPath =
                            directory.filePath("save-as-observer-exception-replacement.FCStd")
                                .toUtf8();
                        EXPECT_TRUE(
                            replacement->saveAsWithOutcome(replPath.constData(), false).succeeded()
                        );
                        replacement->getObject("UnsavedFeature")->Label.setValue(
                            "replacement observer edit"
                        );
                    }
                    file->selectFile(chosenPath);
                    dialog->accept();
                    return;
                }
                auto* box = qobject_cast<QMessageBox*>(dialog);
                if (!box || box->windowTitle() != QStringLiteral("Could not save document")) {
                    ADD_FAILURE() << "Unexpected modal dialog";
                    dialog->reject();
                    return;
                }
                ++failurePrompts;
                clickPromptButton(box, QMessageBox::No);
            });

        saved = closingGui->saveAs();
    }

    EXPECT_FALSE(saved);
    EXPECT_EQ(fileDialogs, 1);
    EXPECT_EQ(failurePrompts, 1);
    EXPECT_FALSE(throwing.armed);
    EXPECT_FALSE(QFileInfo::exists(chosenPath));
    ASSERT_NE(replacement, nullptr);
    EXPECT_TRUE(Gui::Application::Instance->getDocument(replacement)->isModified());
}

TEST_F(CloseAllDocumentsTest, saveAsFileExceptionRetryCanSaveWithDifferentName)
{
    auto* document = createDocument("SaveAsObserverRetry");
    ASSERT_NE(document, nullptr);
    modifyDocument(document);
    document->purgeTouched();
    auto* documentGui = Gui::Application::Instance->getDocument(document);
    ASSERT_NE(documentGui, nullptr);

    auto lane = App::DocumentExecutionLane::find(document->executionHandle().instanceId());
    ASSERT_NE(lane, nullptr);
    lane->requestShutdown("save observer retry failure");
    lane->joinThread();
    ASSERT_NE(document->executionLane(), nullptr);
    ASSERT_TRUE(document->executionLane()->shutdownRequested());

    ThrowingSaveLogger throwing("save observer retry failure");
    const auto rejectedPath = directory.filePath("save-as-retry-rejected.FCStd");
    const auto acceptedPath = directory.filePath("save-as-retry-accepted.FCStd");
    int fileDialogs = 0;
    int failurePrompts = 0;
    bool saved = false;
    {
        SavePromptHandler prompt(
            [](int, QMessageBox*) { ADD_FAILURE() << "Unexpected save prompt"; },
            [&](QDialog* dialog) {
                if (auto* file = qobject_cast<QFileDialog*>(dialog)) {
                    ++fileDialogs;
                    file->selectFile(fileDialogs == 1 ? rejectedPath : acceptedPath);
                    dialog->accept();
                    return;
                }
                auto* box = qobject_cast<QMessageBox*>(dialog);
                if (!box || box->windowTitle() != QStringLiteral("Could not save document")) {
                    ADD_FAILURE() << "Unexpected modal dialog";
                    dialog->reject();
                    return;
                }
                ++failurePrompts;
                document->shutdownExecutionLane();
                clickPromptButton(box, QMessageBox::Yes);
            });

        saved = documentGui->saveAs();
    }

    EXPECT_TRUE(saved);
    EXPECT_EQ(fileDialogs, 2);
    EXPECT_EQ(failurePrompts, 1);
    EXPECT_FALSE(throwing.armed);
    EXPECT_FALSE(QFileInfo::exists(rejectedPath));
    EXPECT_TRUE(QFileInfo::exists(acceptedPath));
    EXPECT_FALSE(documentGui->isModified());
}

TEST_F(CloseAllDocumentsTest, saveAllStopsWhenSaveAsFails)
{
    auto* failing = createSynchronousDocument("SaveAllSaveAsFailure");
    auto* remaining = createSynchronousDocument("SaveAllSaveAsRemaining");
    ASSERT_NE(failing, nullptr);
    ASSERT_NE(remaining, nullptr);
    saveBaseline(remaining);
    failing->getObject("UnsavedFeature")->Label.setValue("failing chooser edit");
    remaining->getObject("UnsavedFeature")->Label.setValue("remaining chooser edit");
    failing->purgeTouched();
    remaining->purgeTouched();
    auto* failingGui = Gui::Application::Instance->getDocument(failing);
    auto* remainingGui = Gui::Application::Instance->getDocument(remaining);
    ASSERT_NE(failingGui, nullptr);
    ASSERT_NE(remainingGui, nullptr);

    const QString badPath = directory.filePath("save-as-failure.FCStd");
    {
        QFile existing(badPath);
        ASSERT_TRUE(existing.open(QIODevice::WriteOnly));
        ASSERT_EQ(existing.write("existing destination"), qint64(20));
    }
    const auto badPathPermissions = QFile::permissions(badPath);
    const auto restoreBadPathPermissions = qScopeGuard(
        [badPath, badPathPermissions] { QFile::setPermissions(badPath, badPathPermissions); }
    );
    ASSERT_TRUE(QFile::setPermissions(badPath, QFileDevice::ReadOwner));
    int fileDialogs = 0;
    int failurePrompts = 0;
    {
        SavePromptHandler prompt(
            [](int, QMessageBox*) { ADD_FAILURE() << "Unexpected save confirmation prompt"; },
            [&](QDialog* dialog) {
                if (auto* file = qobject_cast<QFileDialog*>(dialog)) {
                    ++fileDialogs;
                    file->setOption(QFileDialog::DontConfirmOverwrite, true);
                    file->selectFile(badPath);
                    dialog->accept();
                    return;
                }
                auto* box = qobject_cast<QMessageBox*>(dialog);
                if (!box) {
                    ADD_FAILURE() << "Unexpected modal dialog";
                    dialog->reject();
                    return;
                }
                if (box->windowTitle() == QStringLiteral("Could not save document")) {
                    ++failurePrompts;
                    clickPromptButton(box, QMessageBox::No);
                    return;
                }
                if (box->windowTitle() == QStringLiteral("Saving document failed")) {
                    ++failurePrompts;
                    box->accept();
                    return;
                }
                ADD_FAILURE() << "Unexpected modal dialog: " << box->windowTitle().toStdString();
                box->reject();
            });
        Gui::Document::saveAll();
    }

    EXPECT_EQ(fileDialogs, 1);
    EXPECT_EQ(failurePrompts, 1);
    EXPECT_TRUE(failingGui->isModified());
    EXPECT_TRUE(remainingGui->isModified());
}

TEST_F(CloseAllDocumentsTest, stableSaveAllSavesAndClosesSynchronousDocuments)
{
    auto* first = createSynchronousDocument("RepreflightSaveAllFirst");
    ASSERT_NE(first, nullptr);
    auto* second = createSynchronousDocument("RepreflightSaveAllSecond");
    ASSERT_NE(second, nullptr);
    saveBaseline(first);
    saveBaseline(second);
    modifyDocument(first);
    modifyDocument(second);
    window->setActiveWindow(Gui::Application::Instance->getDocument(first)->getActiveView());
    ASSERT_EQ(window->activeWindow()->getAppDocument(), first);

    SavePromptHandler prompt([&](int index, QMessageBox* box) {
        EXPECT_EQ(index, 1);
        auto* applyToAll = box->findChild<QCheckBox*>();
        if (!applyToAll) {
            ADD_FAILURE() << "Save prompt has no apply-to-all checkbox";
            box->reject();
            return;
        }
        applyToAll->setChecked(true);
        clickPromptButton(box, QMessageBox::Save);
    });

    runCloseAll();

    EXPECT_EQ(prompt.prompts, 1);
    EXPECT_TRUE(App::GetApplication().getDocuments().empty());
}

TEST_F(CloseAllDocumentsTest, redecidesDocumentEditedDuringItsOwnSavePrompt)
{
    auto* document = createDocument("RepreflightOwnEdit");
    ASSERT_NE(document, nullptr);
    const std::string name = document->getName();
    modifyDocument(document);

    SavePromptHandler prompt([&](int index, QMessageBox* box) {
        if (index == 1) {
            modifyDocument(document, "SecondEdit");
            clickPromptButton(box, QMessageBox::Discard);
            return;
        }
        EXPECT_EQ(index, 2);
        EXPECT_TRUE(box->text().contains(QString::fromStdString(name)));
        clickPromptButton(box, QMessageBox::Discard);
    });

    runCloseAll();

    EXPECT_EQ(prompt.prompts, 2);
    EXPECT_TRUE(App::GetApplication().getDocuments().empty());
}

TEST_F(CloseAllDocumentsTest, replacementDuringPromptGetsItsOwnDecision)
{
    auto* original = createDocument("RepreflightReplaced");
    ASSERT_NE(original, nullptr);
    const std::string name = original->getName();
    modifyDocument(original);

    std::string replacementName;
    SavePromptHandler prompt([&](int index, QMessageBox* box) {
        if (index == 1) {
            EXPECT_TRUE(App::GetApplication().closeDocument(name.c_str()));
            auto* replacement = createDocument(name.c_str());
            if (replacement) {
                replacementName = replacement->getName();
                modifyDocument(replacement);
            }
            clickPromptButton(box, QMessageBox::Discard);
            return;
        }
        EXPECT_EQ(index, 2);
        EXPECT_TRUE(box->text().contains(QString::fromStdString(replacementName)));
        clickPromptButton(box, QMessageBox::Discard);
    });

    runCloseAll();

    EXPECT_EQ(prompt.prompts, 2);
    EXPECT_TRUE(App::GetApplication().getDocuments().empty());
}

TEST_F(CloseAllDocumentsTest, notClosableDocumentAbortsCloseAll)
{
    auto* document = createDocument("RepreflightNotClosable");
    ASSERT_NE(document, nullptr);
    document->setClosable(false);
    int warnings = 0;
    SavePromptHandler prompt(
        [](int, QMessageBox*) { ADD_FAILURE() << "Unexpected save prompt"; },
        [&](QDialog* dialog) {
            auto* box = qobject_cast<QMessageBox*>(dialog);
            if (!box) {
                ADD_FAILURE() << "Expected the not-closable warning";
                dialog->reject();
                return;
            }
            ++warnings;
            box->accept();
        }
    );

    runCloseAll();

    EXPECT_EQ(prompt.prompts, 0);
    EXPECT_EQ(warnings, 1);
    EXPECT_NE(App::GetApplication().getDocument(document->getName()), nullptr);
    document->setClosable(true);
}

TEST_F(CloseAllDocumentsTest, saveAllDoesNotBypassDocumentCloseVeto)
{
    auto* first = createSynchronousDocument("RepreflightVetoSaveAllFirst");
    ASSERT_NE(first, nullptr);
    auto* second = createSynchronousDocument("RepreflightVetoSaveAllSecond");
    ASSERT_NE(second, nullptr);
    saveBaseline(first);
    saveBaseline(second);
    modifyDocument(first);
    modifyDocument(second);
    second->setClosable(false);
    window->setActiveWindow(Gui::Application::Instance->getDocument(first)->getActiveView());
    ASSERT_EQ(window->activeWindow()->getAppDocument(), first);
    const std::string firstName = first->getName();
    const std::string secondName = second->getName();

    int warnings = 0;
    SavePromptHandler prompt(
        [&](int index, QMessageBox* box) {
            EXPECT_EQ(index, 1);
            EXPECT_TRUE(box->text().contains(QString::fromStdString(firstName)));
            auto* applyToAll = box->findChild<QCheckBox*>();
            if (!applyToAll) {
                ADD_FAILURE() << "Save prompt has no apply-to-all checkbox";
                box->reject();
                return;
            }
            applyToAll->setChecked(true);
            clickPromptButton(box, QMessageBox::Save);
        },
        [&](QDialog* dialog) {
            auto* box = qobject_cast<QMessageBox*>(dialog);
            if (!box) {
                ADD_FAILURE() << "Expected the not-closable warning";
                dialog->reject();
                return;
            }
            ++warnings;
            box->accept();
        }
    );

    runCloseAll();

    EXPECT_EQ(prompt.prompts, 1);
    EXPECT_EQ(warnings, 1);
    ASSERT_NE(App::GetApplication().getDocument(firstName.c_str()), nullptr);
    ASSERT_NE(App::GetApplication().getDocument(secondName.c_str()), nullptr);
    EXPECT_FALSE(Gui::Application::Instance->getDocument(first)->isModified());
    expectModified(secondName);
    second->setClosable(true);
}

TEST_F(CloseAllDocumentsTest, discardAllDoesNotBypassDocumentCloseVeto)
{
    auto* first = createSynchronousDocument("RepreflightVetoDiscardAllFirst");
    ASSERT_NE(first, nullptr);
    auto* second = createSynchronousDocument("RepreflightVetoDiscardAllSecond");
    ASSERT_NE(second, nullptr);
    saveBaseline(first);
    saveBaseline(second);
    modifyDocument(first);
    modifyDocument(second);
    second->setClosable(false);
    window->setActiveWindow(Gui::Application::Instance->getDocument(first)->getActiveView());
    ASSERT_EQ(window->activeWindow()->getAppDocument(), first);
    const std::string firstName = first->getName();
    const std::string secondName = second->getName();

    int warnings = 0;
    SavePromptHandler prompt(
        [&](int index, QMessageBox* box) {
            EXPECT_EQ(index, 1);
            EXPECT_TRUE(box->text().contains(QString::fromStdString(firstName)));
            auto* applyToAll = box->findChild<QCheckBox*>();
            if (!applyToAll) {
                ADD_FAILURE() << "Save prompt has no apply-to-all checkbox";
                box->reject();
                return;
            }
            applyToAll->setChecked(true);
            clickPromptButton(box, QMessageBox::Discard);
        },
        [&](QDialog* dialog) {
            auto* box = qobject_cast<QMessageBox*>(dialog);
            if (!box) {
                ADD_FAILURE() << "Expected the not-closable warning";
                dialog->reject();
                return;
            }
            ++warnings;
            box->accept();
        }
    );

    runCloseAll();

    EXPECT_EQ(prompt.prompts, 1);
    EXPECT_EQ(warnings, 1);
    ASSERT_NE(App::GetApplication().getDocument(firstName.c_str()), nullptr);
    ASSERT_NE(App::GetApplication().getDocument(secondName.c_str()), nullptr);
    expectModified(firstName);
    expectModified(secondName);
    second->setClosable(true);
}

TEST_F(CloseAllDocumentsTest, promptDecisionHonorsCloseVetoSetDuringOwnPrompt)
{
    auto* document = createSynchronousDocument("RepreflightOwnPromptVeto");
    ASSERT_NE(document, nullptr);
    saveBaseline(document);
    modifyDocument(document);
    const std::string name = document->getName();
    const auto uid = document->Uid.getValueStr();
    const auto tokens = document->getPersistentFileChangeTokens();

    int warnings = 0;
    SavePromptHandler prompt(
        [&](int index, QMessageBox* box) {
            EXPECT_EQ(index, 1);
            document->setClosable(false);
            clickPromptButton(box, QMessageBox::Discard);
        },
        [&](QDialog* dialog) {
            auto* box = qobject_cast<QMessageBox*>(dialog);
            if (!box) {
                ADD_FAILURE() << "Expected the not-closable warning";
                dialog->reject();
                return;
            }
            ++warnings;
            box->accept();
        }
    );

    runCloseAll();

    EXPECT_EQ(prompt.prompts, 1);
    EXPECT_EQ(warnings, 1);
    auto* live = App::GetApplication().getDocument(name.c_str());
    ASSERT_NE(live, nullptr);
    EXPECT_EQ(live->Uid.getValueStr(), uid);
    EXPECT_EQ(live->getPersistentFileChangeTokens(), tokens);
    expectModified(name);
    live->setClosable(true);
}

TEST_F(CloseAllDocumentsTest, laterPromptHonorsEarlierDocumentCloseVeto)
{
    auto* first = createSynchronousDocument("RepreflightLaterPromptFirst");
    ASSERT_NE(first, nullptr);
    auto* second = createSynchronousDocument("RepreflightLaterPromptSecond");
    ASSERT_NE(second, nullptr);
    saveBaseline(first);
    saveBaseline(second);
    modifyDocument(first);
    modifyDocument(second);
    window->setActiveWindow(Gui::Application::Instance->getDocument(first)->getActiveView());
    ASSERT_EQ(window->activeWindow()->getAppDocument(), first);
    const std::string firstName = first->getName();
    const std::string secondName = second->getName();
    const auto firstUid = first->Uid.getValueStr();
    const auto firstTokens = first->getPersistentFileChangeTokens();

    int warnings = 0;
    SavePromptHandler prompt(
        [&](int index, QMessageBox* box) {
            if (index == 1) {
                EXPECT_TRUE(box->text().contains(QString::fromStdString(firstName)));
                clickPromptButton(box, QMessageBox::Discard);
                return;
            }
            EXPECT_EQ(index, 2);
            EXPECT_TRUE(box->text().contains(QString::fromStdString(secondName)));
            first->setClosable(false);
            clickPromptButton(box, QMessageBox::Discard);
        },
        [&](QDialog* dialog) {
            auto* box = qobject_cast<QMessageBox*>(dialog);
            if (!box) {
                ADD_FAILURE() << "Expected the not-closable warning";
                dialog->reject();
                return;
            }
            ++warnings;
            box->accept();
        }
    );

    runCloseAll();

    EXPECT_EQ(prompt.prompts, 2);
    EXPECT_EQ(warnings, 1);
    auto* liveFirst = App::GetApplication().getDocument(firstName.c_str());
    ASSERT_NE(liveFirst, nullptr);
    auto* liveSecond = App::GetApplication().getDocument(secondName.c_str());
    ASSERT_NE(liveSecond, nullptr);
    EXPECT_EQ(liveFirst->Uid.getValueStr(), firstUid);
    EXPECT_EQ(liveFirst->getPersistentFileChangeTokens(), firstTokens);
    expectModified(firstName);
    expectModified(secondName);
    liveFirst->setClosable(true);
}

TEST_F(CloseAllDocumentsTest, aggregateDecisionHonorsCloseVetoSetDuringDialog)
{
    auto* document = createSynchronousDocument("RepreflightAggregateVeto");
    ASSERT_NE(document, nullptr);
    const std::string name = document->getName();
    const auto uid = document->Uid.getValueStr();
    const auto tokens = document->getPersistentFileChangeTokens();

    int aggregateDecisions = 0;
    int warnings = 0;
    SavePromptHandler prompt(
        [](int index, QMessageBox* box) {
            EXPECT_EQ(index, 1);
            box->button(QMessageBox::Save)->click();
        },
        [&](QDialog* dialog) {
            if (auto* file = qobject_cast<QFileDialog*>(dialog)) {
                file->reject();
                return;
            }
            auto* box = qobject_cast<QMessageBox*>(dialog);
            if (!box) {
                ADD_FAILURE() << "Unexpected modal dialog";
                dialog->reject();
                return;
            }
            if (box->standardButtons() == (QMessageBox::Discard | QMessageBox::Cancel)) {
                ++aggregateDecisions;
                document->setClosable(false);
                clickPromptButton(box, QMessageBox::Discard);
                return;
            }
            ++warnings;
            box->accept();
        }
    );

    runCloseAll();

    EXPECT_EQ(prompt.prompts, 1);
    EXPECT_EQ(aggregateDecisions, 1);
    EXPECT_EQ(warnings, 1);
    auto* live = App::GetApplication().getDocument(name.c_str());
    ASSERT_NE(live, nullptr);
    EXPECT_EQ(live->Uid.getValueStr(), uid);
    EXPECT_EQ(live->getPersistentFileChangeTokens(), tokens);
    expectModified(name);
    live->setClosable(true);
}

TEST_F(CloseAllDocumentsTest, skipSaveAndNonPersistentDocumentsCloseWithoutPrompt)
{
    auto* skipped = createSynchronousDocument("RepreflightSkipped");
    ASSERT_NE(skipped, nullptr);
    Gui::Application::Instance->getDocument(skipped)->markSkipSaveOnClose();
    auto* partial = createSynchronousDocument("RepreflightPartial");
    ASSERT_NE(partial, nullptr);
    partial->setStatus(App::Document::PartialDoc, true);
    auto* temporary = createSynchronousDocument("RepreflightTemporary");
    ASSERT_NE(temporary, nullptr);
    temporary->setStatus(App::Document::TempDoc, true);

    SavePromptHandler prompt([](int, QMessageBox* box) {
        ADD_FAILURE() << "Unexpected save prompt";
        box->reject();
    });

    runCloseAll();

    EXPECT_EQ(prompt.prompts, 0);
    EXPECT_TRUE(App::GetApplication().getDocuments().empty());
}

TEST_F(CloseAllDocumentsTest, pendingLaneCloseDefersWithoutSavePrompt)
{
    auto* document = createSynchronousDocument("RepreflightPending");
    ASSERT_NE(document, nullptr);
    auto* guiDocument = Gui::Application::Instance->getDocument(document);
    ASSERT_NE(guiDocument, nullptr);
    guiDocument->setPendingLaneCloseAfterSave(Gui::Document::PendingLaneCloseKind::Application);

    SavePromptHandler prompt([](int, QMessageBox* box) {
        ADD_FAILURE() << "Unexpected save prompt";
        box->reject();
    });

    runCloseAll();

    EXPECT_EQ(prompt.prompts, 0);
    ASSERT_NE(App::GetApplication().getDocument(document->getName()), nullptr);
    EXPECT_TRUE(guiDocument->isPendingLaneClose());
    EXPECT_EQ(guiDocument->consumePendingLaneClose(), Gui::Document::PendingLaneCloseKind::Application);
    Gui::Application::Instance->getDocument(document)->setModified(false);
}

TEST_F(CloseAllDocumentsTest, saveCompletionKeepsWaitingForNonterminalAndStalledObservations)
{
    using Action = Gui::SaveCommandCompletionAction;
    using State = App::DocumentCommandState;
    App::DocumentCommandSnapshot snapshot;
    for (auto state : {State::Running, State::Cancelling, State::Stalled}) {
        snapshot.state = state;
        EXPECT_EQ(Gui::saveCommandCompletionAction(snapshot), Action::Wait);
    }
    snapshot.state = State::Completed;
    EXPECT_EQ(Gui::saveCommandCompletionAction(snapshot), Action::Completed);
    for (auto state : {State::Failed, State::Cancelled}) {
        snapshot.state = state;
        EXPECT_EQ(Gui::saveCommandCompletionAction(snapshot), Action::Failed);
    }
}

TEST_F(CloseAllDocumentsTest, closeAllRequestsWindowBatchOrApplicationContinuation)
{
    using Kind = Gui::Document::PendingLaneCloseKind;
    EXPECT_EQ(Gui::Document::closeAllPendingLaneCloseKind(true), Kind::AllDocuments);
    EXPECT_EQ(Gui::Document::closeAllPendingLaneCloseKind(false), Kind::Application);
}

TEST_F(CloseAllDocumentsTest, cancelledCloseAllClearsOnlyItsPendingSaveContinuation)
{
    using Kind = Gui::Document::PendingLaneCloseKind;
    auto* batch = createSynchronousDocument("RepreflightCancelPendingBatch");
    auto* single = createSynchronousDocument("RepreflightCancelPendingSingle");
    auto* exit = createSynchronousDocument("RepreflightCancelPendingExit");
    auto* prompting = createSynchronousDocument("RepreflightCancelPrompting");
    ASSERT_TRUE(batch && single && exit && prompting);
    auto* batchGui = Gui::Application::Instance->getDocument(batch);
    auto* singleGui = Gui::Application::Instance->getDocument(single);
    auto* exitGui = Gui::Application::Instance->getDocument(exit);
    ASSERT_TRUE(batchGui && singleGui && exitGui);
    batchGui->setPendingLaneCloseAfterSave(Kind::AllDocuments);
    singleGui->setPendingLaneCloseAfterSave(Kind::Document);
    exitGui->setPendingLaneCloseAfterSave(Kind::Application);
    window->setActiveWindow(batchGui->getActiveView());
    ASSERT_EQ(window->activeWindow()->getAppDocument(), batch);

    SavePromptHandler prompt([&](int index, QMessageBox* box) {
        EXPECT_EQ(index, 1);
        EXPECT_TRUE(box->text().contains(QString::fromStdString(prompting->getName())));
        clickPromptButton(box, QMessageBox::Cancel);
    });
    runCloseAll();

    EXPECT_EQ(prompt.prompts, 1);
    EXPECT_FALSE(batchGui->isPendingLaneClose());
    EXPECT_EQ(singleGui->consumePendingLaneClose(), Kind::Document);
    EXPECT_EQ(exitGui->consumePendingLaneClose(), Kind::Application);
    for (auto* document : {batch, single, exit, prompting}) {
        ASSERT_NE(App::GetApplication().getDocument(document->getName()), nullptr);
        expectModified(document->getName());
    }
}

TEST_F(CloseAllDocumentsTest, cancelledApplicationPreflightClearsItsPendingSaveContinuation)
{
    using Kind = Gui::Document::PendingLaneCloseKind;
    auto* exiting = createSynchronousDocument("RepreflightCancelApplication");
    auto* single = createSynchronousDocument("RepreflightCancelUnrelatedDocument");
    auto* prompting = createSynchronousDocument("RepreflightCancelExitPrompting");
    ASSERT_TRUE(exiting && single && prompting);
    auto* exitGui = Gui::Application::Instance->getDocument(exiting);
    auto* singleGui = Gui::Application::Instance->getDocument(single);
    ASSERT_TRUE(exitGui && singleGui);
    exitGui->setPendingLaneCloseAfterSave(Kind::Application);
    singleGui->setPendingLaneCloseAfterSave(Kind::Document);
    window->setActiveWindow(exitGui->getActiveView());

    SavePromptHandler prompt([&](int index, QMessageBox* box) {
        EXPECT_EQ(index, 1);
        EXPECT_TRUE(box->text().contains(QString::fromStdString(prompting->getName())));
        clickPromptButton(box, QMessageBox::Cancel);
    });
    EXPECT_FALSE(window->closeAllDocuments(false));

    EXPECT_EQ(prompt.prompts, 1);
    EXPECT_FALSE(exitGui->isPendingLaneClose());
    EXPECT_EQ(singleGui->consumePendingLaneClose(), Kind::Document);
    for (auto* document : {exiting, single, prompting}) {
        ASSERT_NE(App::GetApplication().getDocument(document->getName()), nullptr);
        expectModified(document->getName());
    }
}

namespace
{

// A lane test hook ("lane-stall:" recompute key) blocks the owner thread
// without progress, so the watchdog reports the lane Stalled after 5 s.
using namespace std::chrono_literals;

constexpr std::string_view StalledLaneOperationType =
    "FreeCAD.Tests.DocumentExecutionLaneBlockingRecompute";
constexpr const char* StalledLaneToken = "close-all-stalled-lane";
std::atomic_bool StalledLaneStarted {false};
std::mutex StalledLaneMutex;
std::condition_variable StalledLaneCv;
std::stop_source StalledLaneStop;

class StalledLaneOperation final: public App::CollaborativeOperation
{
public:
    std::string_view typeId() const noexcept override
    {
        return StalledLaneOperationType;
    }

    void apply(App::Document&) const override
    {}

    App::CollaborativePostconditionResult checkPostcondition(const App::Document&) const override
    {
        return {true, {}};
    }
};

void registerStalledLaneAdapter()
{
    static std::once_flag registered;
    std::call_once(registered, [] {
        static_cast<void>(App::Internal::CollaborativeOperationRegistrar::registerAdapter(
            std::string(StalledLaneOperationType),
            [](const App::Document&, const App::CollaborativeOperationIntent&) {
                App::CollaborativeOperationPreparation::DetachedTask task =
                    [](const std::stop_token) {
                        {
                            std::lock_guard lock(StalledLaneMutex);
                            StalledLaneStarted = true;
                        }
                        StalledLaneCv.notify_all();
                        static_cast<void>(App::DocumentExecutionStall::run(
                            StalledLaneStop.get_token(),
                            std::chrono::seconds(30)));
                        return std::unique_ptr<const App::CollaborativeOperation> {
                            std::make_unique<const StalledLaneOperation>()};
                    };
                return App::CollaborativeOperationPreparation {
                    {},
                    {},
                    {},
                    std::move(task),
                    App::PreparationPolicy::DetachedInProcess};
            }));
    });
}

}  // namespace

TEST_F(CloseAllDocumentsTest, stalledLaneWithPendingSaveOffersSkipOrKeepWaiting)
{
    using Kind = Gui::Document::PendingLaneCloseKind;
    registerStalledLaneAdapter();
    StalledLaneStop = std::stop_source {};
    StalledLaneStarted = false;

    auto* document = createDocument("StalledLanePendingSave");
    ASSERT_NE(document, nullptr);
    auto* gui = Gui::Application::Instance->getDocument(document);
    ASSERT_NE(gui, nullptr);
    auto handle = document->executionHandle();
    App::DocumentCommand command;
    command.kind = App::DocumentCommandKind::Recompute;
    command.document = handle.identity();
    command.recompute = App::DocumentCommandRecomputePayload {};
    command.recompute->coalescingKey = std::string("lane-stall:") + StalledLaneToken;
    const auto outcome = handle.trySubmit(std::move(command));
    ASSERT_EQ(outcome.result, App::DocumentCommandSubmitResult::Accepted);
    const auto started = std::chrono::steady_clock::now();
    while (!StalledLaneStarted && std::chrono::steady_clock::now() - started < 5s) {
        std::this_thread::sleep_for(5ms);
    }
    ASSERT_TRUE(StalledLaneStarted);
    auto* lane = document->executionLane();
    ASSERT_NE(lane, nullptr);
    const auto release = qScopeGuard([&] {
        StalledLaneStop.request_stop();
        static_cast<void>(
            App::DocumentCommandHandle(outcome.commandId, handle.identity()).cancel("test teardown"));
        const auto deadline = std::chrono::steady_clock::now() + tests::scaledTimeout(10s);
        while (!lane->isIdle() && std::chrono::steady_clock::now() < deadline) {
            QApplication::processEvents();
            std::this_thread::sleep_for(5ms);
        }
        gui->consumePendingLaneClose();
        gui->consumeSkipSaveOnClose();
    });
    gui->setPendingLaneCloseAfterSave(Kind::Application);

    // Before the watchdog marks the lane stalled, defer without offering skip.
    ASSERT_FALSE(lane->isWatchdogStalled());
    {
        SavePromptHandler noDialog({}, [](QDialog* dialog) {
            ADD_FAILURE() << "Unexpected dialog before lane stalled: "
                          << dialog->windowTitle().toStdString();
            dialog->reject();
        });
        EXPECT_FALSE(window->closeAllDocuments(false));
    }
    EXPECT_TRUE(gui->isPendingLaneClose());

    while (!lane->isWatchdogStalled()
           && std::chrono::steady_clock::now() - started < tests::scaledTimeout(15s)) {
        std::this_thread::sleep_for(50ms);
    }
    ASSERT_TRUE(lane->isWatchdogStalled());

    // Keep waiting: the choice is offered and the save continuation stays.
    int dialogs = 0;
    {
        SavePromptHandler keepWaiting({}, [&](QDialog* dialog) {
            ++dialogs;
            EXPECT_EQ(dialog->windowTitle(), QStringLiteral("Document execution stalled"));
            auto* box = qobject_cast<QMessageBox*>(dialog);
            ASSERT_NE(box, nullptr);
            clickPromptButton(box, QMessageBox::No);
        });
        EXPECT_FALSE(window->closeAllDocuments(false));
    }
    EXPECT_EQ(dialogs, 1);
    EXPECT_TRUE(gui->isPendingLaneClose());

    // Skip: the stalled document no longer defers the close.
    {
        SavePromptHandler skip({}, [&](QDialog* dialog) {
            ++dialogs;
            auto* box = qobject_cast<QMessageBox*>(dialog);
            ASSERT_NE(box, nullptr);
            clickPromptButton(box, QMessageBox::Yes);
        });
        EXPECT_TRUE(window->closeAllDocuments(false));
    }
    EXPECT_EQ(dialogs, 2);
    EXPECT_FALSE(gui->isPendingLaneClose());
    EXPECT_TRUE(gui->consumeSkipSaveOnClose());
}

TEST_F(CloseAllDocumentsTest, stalledSubmitDocumentCloseClearsPendingSaveAndWaitsUntilTerminalFailure)
{
    using Kind = Gui::Document::PendingLaneCloseKind;
    registerStalledLaneAdapter();
    StalledLaneStop = std::stop_source {};
    StalledLaneStarted = false;

    auto* document = createDocument("StalledSubmitClosePendingSave");
    ASSERT_NE(document, nullptr);
    const std::string name = document->getName();
    auto* gui = Gui::Application::Instance->getDocument(document);
    ASSERT_NE(gui, nullptr);
    auto handle = document->executionHandle();
    App::DocumentCommand command;
    command.kind = App::DocumentCommandKind::Recompute;
    command.document = handle.identity();
    command.recompute = App::DocumentCommandRecomputePayload {};
    command.recompute->coalescingKey = std::string("lane-stall:") + StalledLaneToken;
    const auto outcome = handle.trySubmit(std::move(command));
    ASSERT_EQ(outcome.result, App::DocumentCommandSubmitResult::Accepted);

    const auto started = std::chrono::steady_clock::now();
    while (!StalledLaneStarted
           && std::chrono::steady_clock::now() - started < tests::scaledTimeout(5s)) {
        std::this_thread::sleep_for(5ms);
    }
    ASSERT_TRUE(StalledLaneStarted);
    auto* lane = document->executionLane();
    ASSERT_NE(lane, nullptr);

    class CloseRequestObserver final: public QObject
    {
    public:
        bool observed {false};

    protected:
        bool eventFilter(QObject*, QEvent* event) override
        {
            if (event->type() != QEvent::Close) {
                return false;
            }
            observed = true;
            event->ignore();
            return true;
        }
    } observer;
    window->installEventFilter(&observer);

    const auto release = qScopeGuard([&] {
        window->removeEventFilter(&observer);
        StalledLaneStop.request_stop();
        static_cast<void>(
            App::DocumentCommandHandle(outcome.commandId, handle.identity()).cancel("test teardown"));
        if (auto* live = App::GetApplication().getDocument(name.c_str())) {
            auto* liveLane = live->executionLane();
            const auto deadline = std::chrono::steady_clock::now() + tests::scaledTimeout(10s);
            while (liveLane && !liveLane->isIdle() && std::chrono::steady_clock::now() < deadline) {
                QApplication::processEvents();
                std::this_thread::sleep_for(5ms);
            }
            if (auto* liveGui = Gui::Application::Instance->getDocument(live)) {
                liveGui->consumePendingLaneClose();
                liveGui->consumeSkipSaveOnClose();
            }
        }
    });

    while (!lane->isWatchdogStalled()
           && std::chrono::steady_clock::now() - started < tests::scaledTimeout(15s)) {
        std::this_thread::sleep_for(50ms);
    }
    ASSERT_TRUE(lane->isWatchdogStalled());
    App::DocumentCommandHandle commandHandle(outcome.commandId, handle.identity());
    ASSERT_EQ(commandHandle.status().state, App::DocumentCommandState::Stalled);

    // While stalled, save completion polling keeps waiting and retains the pending intent.
    gui->setPendingLaneCloseAfterSave(Kind::AllDocuments);
    Gui::scheduleSaveCommandCompletion(name.c_str(), handle.identity(), outcome.commandId);
    {
        SavePromptHandler noDialog({}, [](QDialog* dialog) {
            ADD_FAILURE() << "Unexpected dialog while stalled save completion waits: "
                          << dialog->windowTitle().toStdString();
            dialog->reject();
        });
        QEventLoop waitLoop;
        QTimer::singleShot(tests::scaledTimeout(200ms), &waitLoop, &QEventLoop::quit);
        waitLoop.exec();
    }
    EXPECT_TRUE(gui->isPendingLaneClose());
    EXPECT_FALSE(observer.observed);

    // Direct close while stalled: Keep waiting leaves pending intent and does not close window.
    int stalledDialogs = 0;
    {
        SavePromptHandler keepWaiting({}, [&](QDialog* dialog) {
            ++stalledDialogs;
            EXPECT_EQ(dialog->windowTitle(), QStringLiteral("Document execution stalled"));
            auto* box = qobject_cast<QMessageBox*>(dialog);
            ASSERT_NE(box, nullptr);
            clickPromptButton(box, QMessageBox::No);
        });
        EXPECT_FALSE(Gui::submitDocumentClose(*document, /*allowApplicationClose=*/true));
    }
    EXPECT_EQ(stalledDialogs, 1);
    EXPECT_FALSE(observer.observed);
    EXPECT_TRUE(gui->isPendingLaneClose());
    EXPECT_FALSE(gui->skipsSaveOnClose());

    // Direct close while stalled: Skip clears pending intent, marks skip-save, and requests window close.
    {
        SavePromptHandler skip({}, [&](QDialog* dialog) {
            ++stalledDialogs;
            EXPECT_EQ(dialog->windowTitle(), QStringLiteral("Document execution stalled"));
            auto* box = qobject_cast<QMessageBox*>(dialog);
            ASSERT_NE(box, nullptr);
            clickPromptButton(box, QMessageBox::Yes);
        });
        EXPECT_FALSE(Gui::submitDocumentClose(*document, /*allowApplicationClose=*/true));
    }
    EXPECT_EQ(stalledDialogs, 2);
    EXPECT_TRUE(observer.observed);
    EXPECT_FALSE(gui->isPendingLaneClose());
    EXPECT_TRUE(gui->skipsSaveOnClose());

    // The follow-up closeAllDocuments(false) triggered by window->close() must not prompt again.
    {
        SavePromptHandler noSecondPrompt({}, [](QDialog* dialog) {
            ADD_FAILURE() << "Unexpected second stalled prompt: "
                          << dialog->windowTitle().toStdString();
            dialog->reject();
        });
        EXPECT_TRUE(window->closeAllDocuments(false));
    }

    // When the stalled save reaches a terminal failure, completion offers Close Without Saving
    // and resumes the recorded ordinary Close All continuation without closing the window.
    gui->consumeSkipSaveOnClose();
    gui->setPendingLaneCloseAfterSave(Kind::AllDocuments);
    observer.observed = false;
    int saveFailedDialogs = 0;
    SavePromptHandler saveFailed(
        [](int, QMessageBox* box) {
            ADD_FAILURE() << "Unexpected save prompt after Close Without Saving";
            box->reject();
        },
        [&](QDialog* dialog) {
            auto* box = qobject_cast<QMessageBox*>(dialog);
            if (!box || box->standardButtons() != (QMessageBox::Discard | QMessageBox::Cancel)) {
                ADD_FAILURE() << "Expected Save failed dialog, got: "
                              << dialog->windowTitle().toStdString();
                dialog->reject();
                return;
            }
            ++saveFailedDialogs;
            clickPromptButton(box, QMessageBox::Discard);
        });

    QEventLoop completion;
    const fastsignals::scoped_connection closed =
        App::GetApplication().signalDeletedDocument.connect([&] { completion.quit(); });
    static_cast<void>(commandHandle.cancel("test terminal failure"));
    StalledLaneStop.request_stop();
    if (App::GetApplication().getDocument(name.c_str())) {
        QTimer::singleShot(tests::scaledTimeout(30s), &completion, &QEventLoop::quit);
        completion.exec();
    }

    EXPECT_EQ(saveFailedDialogs, 1);
    EXPECT_EQ(App::GetApplication().getDocument(name.c_str()), nullptr);
    EXPECT_FALSE(observer.observed);
    EXPECT_TRUE(window->isVisible());
}

TEST_F(CloseAllDocumentsTest, busyLaneQueuesCloseOfGlobalTransaction)
{
    HeldDocument held;
    startHeldDocument(held, "BusyTransactionClose");
    ASSERT_NE(held.blocker, nullptr);
    auto& application = App::GetApplication();
    application.setActiveDocument(static_cast<App::Document*>(nullptr));
    const int id = application.openGlobalTransaction(
        App::TransactionName {.name = "Busy global", .temporary = false}
    );
    ASSERT_NE(id, App::NullTransaction);
    application.setActiveDocument(held.document);
    held.target->Label.setValue("pending busy");
    ASSERT_EQ(held.document->getBookedTransactionID(), id);
    held.blocker->touch();
    Gui::Command::updateActive();
    ASSERT_TRUE(waitForBlockerStarted(held.blocker));

    EXPECT_TRUE(application.closeActiveTransaction(App::TransactionCloseMode::Commit, id));
    expectCloseQueued(held, id, "Busy global");
    {
        // Ending an AutoTransaction of the queued id must not close it again.
        App::AutoTransaction transaction(id);
    }
    expectCloseQueued(held, id, "Busy global");

    ASSERT_TRUE(held.releaseAndWaitIdle());
    expectTransactionClosed(held, id);
    EXPECT_STREQ(held.target->Label.getValue(), "pending busy");
    EXPECT_EQ(held.document->getAvailableUndos(), 1);
    ASSERT_TRUE(held.document->undo());
    EXPECT_STREQ(held.target->Label.getValue(), "before");
}

TEST_F(CloseAllDocumentsTest, closeFailureOnOwnerRestoresTransactionState)
{
    auto& application = App::GetApplication();
    auto* document = createDocument("OwnerCloseFailure");
    ASSERT_NE(document, nullptr);
    auto* target = document->addObject("App::FeatureTest", "TransactionTarget");
    ASSERT_NE(target, nullptr);
    target->Label.setValue("before");
    document->clearUndos();
    auto* lane = document->executionLane();
    ASSERT_NE(lane, nullptr);
    ASSERT_TRUE(waitForLaneIdle(lane));
    const int id = document->openTransaction("Close failure");
    ASSERT_NE(id, App::NullTransaction);
    target->Label.setValue("changed");
    ASSERT_EQ(document->getBookedTransactionID(), id);
    ASSERT_TRUE(document->hasPendingTransaction());

    {
        App::ScopedDocumentMutation blocked(*document);
        EXPECT_THROW(
            application.closeActiveTransaction(App::TransactionCloseMode::Commit, id),
            Base::RuntimeError
        );
    }
    EXPECT_TRUE(application.transactionIsActive(id));
    EXPECT_EQ(application.getTransactionName(id), "Close failure");
    EXPECT_EQ(application.getGlobalTransaction(), App::NullTransaction);
    EXPECT_EQ(document->getBookedTransactionID(), id);
    EXPECT_TRUE(document->hasPendingTransaction());
    EXPECT_STREQ(target->Label.getValue(), "changed");
    EXPECT_TRUE(application.abortTransaction(id));
    EXPECT_FALSE(application.transactionIsActive(id));
    EXPECT_STREQ(target->Label.getValue(), "before");
}

TEST_F(CloseAllDocumentsTest, autoTransactionDestructorReportsCloseFailure)
{
    auto& application = App::GetApplication();
    auto* document = createDocument("AutoCloseFailure");
    ASSERT_NE(document, nullptr);
    auto* target = document->addObject("App::FeatureTest", "TransactionTarget");
    ASSERT_NE(target, nullptr);
    target->Label.setValue("before");
    document->clearUndos();
    auto* lane = document->executionLane();
    ASSERT_NE(lane, nullptr);
    ASSERT_TRUE(waitForLaneIdle(lane));
    const int id = document->openTransaction("Auto close failure");
    ASSERT_NE(id, App::NullTransaction);
    target->Label.setValue("changed");

    {
        App::ScopedDocumentMutation blocked(*document);
        EXPECT_NO_THROW({ App::AutoTransaction transaction(id); });
    }
    // The close failed, so the transaction is still open and can be closed normally.
    EXPECT_TRUE(application.transactionIsActive(id));
    EXPECT_EQ(document->getBookedTransactionID(), id);
    EXPECT_STREQ(target->Label.getValue(), "changed");
    {
        App::AutoTransaction transaction(id);
    }
    EXPECT_FALSE(application.transactionIsActive(id));
    EXPECT_EQ(document->getAvailableUndos(), 1);
}

TEST_F(CloseAllDocumentsTest, wouldBlockFromStartedCloseIsNotQueued)
{
    auto& application = App::GetApplication();
    auto* document = createDocument("StartedCloseWouldBlock");
    ASSERT_NE(document, nullptr);
    auto* target = document->addObject("App::FeatureTest", "TransactionTarget");
    ASSERT_NE(target, nullptr);
    target->Label.setValue("before");
    document->clearUndos();
    auto* lane = document->executionLane();
    ASSERT_NE(lane, nullptr);
    ASSERT_TRUE(waitForLaneIdle(lane));
    const int id = document->openTransaction("Started close");
    ASSERT_NE(id, App::NullTransaction);
    target->Label.setValue("changed");

    std::atomic<int> commits {0};
    {
        const fastsignals::scoped_connection connection = document->signalCommitTransaction.connect(
            [&commits](const App::Document&) {
                ++commits;
                throw App::DocumentWouldBlock("test commit observer");
            }
        );
        // The close already ran on the owner: report the failure, do not close a second time.
        EXPECT_THROW(
            application.closeActiveTransaction(App::TransactionCloseMode::Commit, id),
            App::DocumentWouldBlock
        );
        ASSERT_TRUE(waitForLaneIdle(lane));
    }
    EXPECT_EQ(commits.load(), 1);
    EXPECT_STREQ(target->Label.getValue(), "changed");
    EXPECT_EQ(document->getAvailableUndos(), 1);
    static_cast<void>(application.abortTransaction(id));
    expectDocumentTransactionUsable(*document, target);
}

TEST_F(CloseAllDocumentsTest, closingLaneRestoresTransactionState)
{
    auto& application = App::GetApplication();
    auto* document = createDocument("ClosingLaneTransaction");
    ASSERT_NE(document, nullptr);
    const std::string name = document->getName();
    auto handle = document->executionHandle();
    auto lanePin = App::DocumentExecutionLane::find(handle.instanceId());
    ASSERT_NE(lanePin, nullptr);
    auto* target = document->addObject("App::FeatureTest", "TransactionTarget");
    ASSERT_NE(target, nullptr);
    target->Label.setValue("before");
    document->clearUndos();
    const int id = document->openTransaction("Closing lane");
    ASSERT_NE(id, App::NullTransaction);
    target->Label.setValue("changed");
    ASSERT_EQ(document->getBookedTransactionID(), id);
    ASSERT_TRUE(document->hasPendingTransaction());
    lanePin->requestShutdown("test closing lane");
    lanePin->joinThread();

    EXPECT_THROW(
        application.closeActiveTransaction(App::TransactionCloseMode::Commit, id),
        App::DocumentWouldBlock
    );
    EXPECT_TRUE(application.transactionIsActive(id));
    EXPECT_EQ(application.getTransactionName(id), "Closing lane");
    EXPECT_EQ(application.getGlobalTransaction(), App::NullTransaction);
    EXPECT_EQ(document->getBookedTransactionID(), id);
    EXPECT_TRUE(document->hasPendingTransaction());
    EXPECT_STREQ(target->Label.getValue(), "changed");
    ASSERT_TRUE(application.closeDocument(name.c_str()));
}

TEST_F(CloseAllDocumentsTest, commitCommandQueuesCloseWhileRecomputeHeld)
{
    HeldDocument held;
    startHeldDocument(held, "QueuedCommitCommand");
    ASSERT_NE(held.blocker, nullptr);
    int opened = App::NullTransaction;
    openCommandAndHoldRecompute(held, "Queued commit", opened);
    ASSERT_NE(opened, App::NullTransaction);
    CloseCounters counters(*held.document);

    EXPECT_NO_THROW(held.command->commitCommand());
    EXPECT_EQ(held.command->transactionID(), App::NullTransaction);
    expectCloseQueued(held, opened, "Queued commit");

    ASSERT_TRUE(held.releaseAndWaitIdle());
    EXPECT_EQ(counters.commits.load(), 1);
    expectTransactionClosed(held, opened);
    const auto undoNames = held.document->getAvailableUndoNames();
    ASSERT_EQ(undoNames.size(), 1u);
    EXPECT_EQ(undoNames.front(), "Queued commit");
    ASSERT_TRUE(held.document->undo());
    EXPECT_STREQ(held.target->Label.getValue(), "before");
}

TEST_F(CloseAllDocumentsTest, abortCommandQueuesCloseWhileRecomputeHeld)
{
    HeldDocument held;
    startHeldDocument(held, "QueuedAbortCommand");
    ASSERT_NE(held.blocker, nullptr);
    int opened = App::NullTransaction;
    openCommandAndHoldRecompute(held, "Queued abort", opened);
    ASSERT_NE(opened, App::NullTransaction);
    CloseCounters counters(*held.document);

    EXPECT_NO_THROW(held.command->abortCommand());
    EXPECT_EQ(held.command->transactionID(), App::NullTransaction);
    expectCloseQueued(held, opened, "Queued abort");

    ASSERT_TRUE(held.releaseAndWaitIdle());
    EXPECT_EQ(counters.aborts.load(), 1);
    expectTransactionClosed(held, opened);
    EXPECT_STREQ(held.target->Label.getValue(), "before");
    EXPECT_EQ(held.document->getAvailableUndos(), 0);
}

TEST_F(CloseAllDocumentsTest, queuedCloseDoesNotCloseNextTransaction)
{
    HeldDocument held;
    startHeldDocument(held, "QueuedCloseNextTransaction");
    ASSERT_NE(held.blocker, nullptr);
    auto& application = App::GetApplication();
    int opened = App::NullTransaction;
    openCommandAndHoldRecompute(held, "Queued close next", opened);
    ASSERT_NE(opened, App::NullTransaction);
    EXPECT_NO_THROW(held.command->commitCommand());
    ASSERT_TRUE(application.transactionIsActive(opened));

    // The next command opens its transaction before the queued close runs.
    auto* document = held.document;
    auto* target = held.target;
    auto nextId = std::make_shared<std::atomic<int>>(App::NullTransaction);
    auto nextFuture = held.lane->postToOwner([document, target, nextId] {
        nextId->store(
            document->setActiveTransaction(
                App::TransactionName {.name = "Next command", .temporary = false}
            ),
            std::memory_order_release
        );
        target->Label.setValue("next command");
    });

    ASSERT_TRUE(held.releaseAndWaitIdle());
    ASSERT_EQ(
        nextFuture.wait_for(tests::scaledTimeout(std::chrono::seconds(10))),
        std::future_status::ready
    );
    EXPECT_NO_THROW(nextFuture.get());
    const int next = nextId->load(std::memory_order_acquire);
    ASSERT_NE(next, App::NullTransaction);
    ASSERT_NE(next, opened);
    EXPECT_FALSE(application.transactionIsActive(opened));
    EXPECT_TRUE(application.transactionIsActive(next));
    EXPECT_EQ(application.getTransactionName(next), "Next command");
    EXPECT_EQ(document->getBookedTransactionID(), next);
    EXPECT_STREQ(target->Label.getValue(), "next command");
    // The committed step and the still open "Next command" step.
    EXPECT_EQ(document->getAvailableUndos(), 2);
    ASSERT_TRUE(application.abortTransaction(next));
    EXPECT_EQ(document->getBookedTransactionID(), App::NullTransaction);
    EXPECT_STREQ(target->Label.getValue(), "changed");
    EXPECT_EQ(document->getAvailableUndos(), 1);
}

TEST_F(CloseAllDocumentsTest, queuedCloseReportsBlockedDocument)
{
    HeldDocument held;
    startHeldDocument(held, "QueuedCloseBlocked");
    ASSERT_NE(held.blocker, nullptr);
    int opened = App::NullTransaction;
    openCommandAndHoldRecompute(held, "Blocked queued close", opened);
    ASSERT_NE(opened, App::NullTransaction);
    CloseCounters counters(*held.document);
    EXPECT_NO_THROW(held.command->commitCommand());
    expectCloseQueued(held, opened, "Blocked queued close");

    // Runs before the queued close, which then finds the document blocked.
    const auto blocked = std::make_shared<std::unique_ptr<App::ScopedDocumentMutation>>();
    auto blockedFuture = held.lane->postToOwner([blocked, document = held.document] {
        *blocked = std::make_unique<App::ScopedDocumentMutation>(*document);
    });
    ASSERT_TRUE(held.releaseAndWaitIdle());
    EXPECT_NO_THROW(blockedFuture.get());
    ASSERT_NE(*blocked, nullptr);
    blocked->reset();

    // The failed close changed nothing in the document.
    EXPECT_EQ(counters.commits.load(), 0);
    EXPECT_EQ(held.document->getBookedTransactionID(), opened);
    EXPECT_STREQ(held.target->Label.getValue(), "changed");
    held.document->commitTransaction();
    expectTransactionClosed(held, opened);
    expectDocumentTransactionUsable(*held.document, held.target);
}

TEST_F(CloseAllDocumentsTest, queuedCloseReportsObserverFailure)
{
    HeldDocument held;
    startHeldDocument(held, "QueuedCloseObserver");
    ASSERT_NE(held.blocker, nullptr);
    int opened = App::NullTransaction;
    openCommandAndHoldRecompute(held, "Failing observer", opened);
    ASSERT_NE(opened, App::NullTransaction);
    std::atomic<int> commits {0};
    {
        const fastsignals::scoped_connection connection
            = held.document->signalCommitTransaction.connect([&commits](const App::Document&) {
                  ++commits;
                  throw std::runtime_error("test commit observer");
              });
        EXPECT_NO_THROW(held.command->commitCommand());
        expectCloseQueued(held, opened, "Failing observer");
        ASSERT_TRUE(held.releaseAndWaitIdle());
    }
    EXPECT_EQ(commits.load(), 1);
    expectTransactionClosed(held, opened);
    EXPECT_STREQ(held.target->Label.getValue(), "changed");
    expectDocumentTransactionUsable(*held.document, held.target);
}

TEST_F(CloseAllDocumentsTest, secondCloseOfQueuedTransactionReturnsFalse)
{
    HeldDocument held;
    startHeldDocument(held, "SecondQueuedClose");
    ASSERT_NE(held.blocker, nullptr);
    auto& application = App::GetApplication();
    int opened = App::NullTransaction;
    openCommandAndHoldRecompute(held, "Single queued close", opened);
    ASSERT_NE(opened, App::NullTransaction);
    CloseCounters counters(*held.document);

    EXPECT_NO_THROW(held.command->commitCommand());
    EXPECT_FALSE(application.closeActiveTransaction(App::TransactionCloseMode::Commit, opened));
    EXPECT_FALSE(application.closeActiveTransaction(App::TransactionCloseMode::Abort, opened));
    expectCloseQueued(held, opened, "Single queued close");

    ASSERT_TRUE(held.releaseAndWaitIdle());
    EXPECT_EQ(counters.commits.load(), 1);
    EXPECT_EQ(counters.aborts.load(), 0);
    expectTransactionClosed(held, opened);
    EXPECT_STREQ(held.target->Label.getValue(), "changed");
    const auto undoNames = held.document->getAvailableUndoNames();
    ASSERT_EQ(undoNames.size(), 1u);
    EXPECT_EQ(undoNames.front(), "Single queued close");
}

TEST_F(CloseAllDocumentsTest, abortClosesIdleParticipantAndQueuesBusyOne)
{
    HeldDocument held;
    startHeldDocument(held, "AbortQueueBusy");
    ASSERT_NE(held.blocker, nullptr);
    auto& application = App::GetApplication();
    auto* idleDocument = createDocument("AbortQueueIdle", false);
    ASSERT_NE(idleDocument, nullptr);
    auto* idleTarget = idleDocument->addObject("App::FeatureTest", "IdleTarget");
    ASSERT_NE(idleTarget, nullptr);
    idleTarget->Label.setValue("before idle");
    idleDocument->clearUndos();
    const int id = held.document->openTransaction("Shared abort");
    ASSERT_NE(id, App::NullTransaction);
    ASSERT_EQ(idleDocument->openTransaction("Shared abort", id), id);
    held.target->Label.setValue("changed busy");
    idleTarget->Label.setValue("changed idle");
    held.blocker->touch();
    Gui::Command::updateActive();
    ASSERT_TRUE(waitForBlockerStarted(held.blocker));

    EXPECT_TRUE(application.abortTransaction(id));
    EXPECT_TRUE(application.transactionIsActive(id));
    EXPECT_EQ(idleDocument->getBookedTransactionID(), App::NullTransaction);
    EXPECT_STREQ(idleTarget->Label.getValue(), "before idle");
    EXPECT_EQ(held.document->getBookedTransactionID(), id);
    EXPECT_STREQ(held.target->Label.getValue(), "changed busy");

    ASSERT_TRUE(held.releaseAndWaitIdle());
    expectTransactionClosed(held, id);
    EXPECT_STREQ(held.target->Label.getValue(), "before");
    EXPECT_EQ(held.document->getAvailableUndos(), 0);
}

TEST_F(CloseAllDocumentsTest, laneCloseDropsQueuedClose)
{
    HeldDocument held;
    startHeldDocument(held, "DroppedQueuedClose");
    ASSERT_NE(held.blocker, nullptr);
    auto& application = App::GetApplication();
    int opened = App::NullTransaction;
    openCommandAndHoldRecompute(held, "Dropped queued close", opened);
    ASSERT_NE(opened, App::NullTransaction);
    CloseCounters counters(*held.document);
    EXPECT_NO_THROW(held.command->commitCommand());
    ASSERT_TRUE(application.transactionIsActive(opened));

    // Application::closeDocument() drops the queued tasks this way once it cannot be undone.
    held.lane->commitApplicationClose();
    held.lane->cancelApplicationClose();
    EXPECT_FALSE(application.transactionIsActive(opened));

    ASSERT_TRUE(held.releaseAndWaitIdle());
    EXPECT_EQ(counters.commits.load(), 0);
    // The dropped close never ran, so the transaction is still open in the document.
    EXPECT_EQ(held.document->getBookedTransactionID(), opened);
    EXPECT_FALSE(application.transactionIsActive(opened));
}

TEST_F(CloseAllDocumentsTest, refreshSubmitsHeldRecomputeWithoutTransaction)
{
    runHeldRecomputeCommand("HeldRecomputeRefresh", "Std_Refresh", false);
}

TEST_F(CloseAllDocumentsTest, recomputeSubmitsHeldRecomputeWithoutTransaction)
{
    runHeldRecomputeCommand("HeldRecomputeDocument", "Std_Recompute", false);
}

TEST_F(CloseAllDocumentsTest, recomputeSelectionSubmitsHeldRecomputeWithoutTransaction)
{
    runHeldRecomputeCommand("HeldRecomputeSelection", "Std_Recompute", true);
}

TEST_F(CloseAllDocumentsTest, prepareImmediateSaveSubmitsHeldRecomputeWithoutTransaction)
{
    runHeldRecomputeSave();
}

TEST_F(CloseAllDocumentsTest, cleanDocumentClosesWithoutActiveWindow)
{
    auto* document = createDocument("RepreflightNoActiveWindow", false);
    ASSERT_NE(document, nullptr);
    window->setActiveWindow(nullptr);
    ASSERT_EQ(window->activeWindow(), nullptr);

    SavePromptHandler prompt([](int, QMessageBox* box) {
        ADD_FAILURE() << "Unexpected save prompt";
        box->reject();
    });

    runCloseAll();

    EXPECT_EQ(prompt.prompts, 0);
    EXPECT_TRUE(App::GetApplication().getDocuments().empty());
}

TEST_F(CloseAllDocumentsTest, saveAllSkipsDecidedCleanAndEditedDocuments)
{
    auto* clean = createDocument("RepreflightAllClean");
    ASSERT_NE(clean, nullptr);
    auto* first = createSynchronousDocument("RepreflightAllFirst");
    ASSERT_NE(first, nullptr);
    auto* second = createSynchronousDocument("RepreflightAllSecond");
    ASSERT_NE(second, nullptr);
    saveBaseline(first);
    saveBaseline(second);
    modifyDocument(first);
    modifyDocument(second);
    window->setActiveWindow(Gui::Application::Instance->getDocument(clean)->getActiveView());
    ASSERT_EQ(window->activeWindow()->getAppDocument(), clean);

    SavePromptHandler prompt([&](int index, QMessageBox* box) {
        if (index == 1) {
            EXPECT_TRUE(box->text().contains(QString::fromStdString(first->getName())));
            auto* applyToAll = box->findChild<QCheckBox*>();
            if (!applyToAll) {
                ADD_FAILURE() << "Save prompt has no apply-to-all checkbox";
                box->reject();
                return;
            }
            applyToAll->setChecked(true);
            modifyDocument(second, "DuringPromptEdit");
            clickPromptButton(box, QMessageBox::Save);
            return;
        }
        EXPECT_EQ(index, 2);
        EXPECT_TRUE(box->text().contains(QString::fromStdString(second->getName())));
        clickPromptButton(box, QMessageBox::Discard);
    });

    runCloseAll();

    EXPECT_EQ(prompt.prompts, 2);
    EXPECT_TRUE(App::GetApplication().getDocuments().empty());
}

TEST_F(CloseAllDocumentsTest, unsavedDocumentSavesThroughSaveAs)
{
    auto* document = createSynchronousDocument("RepreflightSaveAs");
    ASSERT_NE(document, nullptr);
    const auto path = directory.filePath("repreflight-save-as.FCStd");
    int saveAsDecisions = 0;
    SavePromptHandler prompt(
        [](int, QMessageBox* box) { box->button(QMessageBox::Save)->click(); },
        [&](QDialog* dialog) {
            auto* file = qobject_cast<QFileDialog*>(dialog);
            if (!file) {
                ADD_FAILURE() << "Expected Save As";
                dialog->reject();
                return;
            }
            ++saveAsDecisions;
            file->selectFile(path);
            dialog->accept();
        }
    );

    runCloseAll();

    EXPECT_EQ(prompt.prompts, 1);
    EXPECT_EQ(saveAsDecisions, 1);
    EXPECT_TRUE(App::GetApplication().getDocuments().empty());
}

TEST_F(CloseAllDocumentsTest, olderVersionSaveAsReportsSuccessWithoutSecondSave)
{
    auto* document = openOlderVersionDocument("OlderVersionSaveAs");
    ASSERT_NE(document, nullptr);
    ASSERT_STREQ(document->getProgramVersion(), "0.21R1");
    auto* gui = Gui::Application::Instance->getDocument(document);
    ASSERT_NE(gui, nullptr);
    documentPreferences->SetBool("DisableVersionCheckOnSave", false);

    const QString path = directory.filePath("older-version-new-path.FCStd");
    std::vector<std::string> savedPaths;
    fastsignals::scoped_connection saveStarts = document->signalStartSave.connect(
        [&](const App::Document&, const std::string& savedPath) {
            savedPaths.push_back(savedPath);
        });

    int warnings = 0;
    int saveAsDecisions = 0;
    SavePromptHandler prompt(
        [](int, QMessageBox*) { ADD_FAILURE() << "Unexpected save prompt"; },
        [&](QDialog* dialog) {
            if (auto* box = qobject_cast<QMessageBox*>(dialog)) {
                ++warnings;
                clickSaveAsWarning(box);
                return;
            }
            auto* file = qobject_cast<QFileDialog*>(dialog);
            if (!file) {
                ADD_FAILURE() << "Expected older-version warning or Save As";
                dialog->reject();
                return;
            }
            ++saveAsDecisions;
            file->selectFile(path);
            dialog->accept();
        }
    );

    EXPECT_TRUE(gui->save());
    EXPECT_EQ(warnings, 1);
    EXPECT_EQ(saveAsDecisions, 1);
    ASSERT_EQ(savedPaths.size(), 1u);
    EXPECT_EQ(savedPaths.front(), path.toStdString());
    EXPECT_EQ(QString::fromStdString(document->FileName.getStrValue()), path);
    EXPECT_TRUE(QFileInfo::exists(path));
    EXPECT_FALSE(gui->isModified());
}

TEST_F(CloseAllDocumentsTest, olderVersionCancellationReportsFailure)
{
    auto* document = openOlderVersionDocument("OlderVersionCancel");
    ASSERT_NE(document, nullptr);
    auto* gui = Gui::Application::Instance->getDocument(document);
    ASSERT_NE(gui, nullptr);
    const std::string fileName = document->FileName.getStrValue();
    documentPreferences->SetBool("DisableVersionCheckOnSave", false);

    std::vector<std::string> savedPaths;
    fastsignals::scoped_connection saveStarts = document->signalStartSave.connect(
        [&](const App::Document&, const std::string& savedPath) {
            savedPaths.push_back(savedPath);
        });

    bool cancelWarning = false;
    int warnings = 0;
    int saveAsDecisions = 0;
    SavePromptHandler prompt(
        [](int, QMessageBox*) { ADD_FAILURE() << "Unexpected save prompt"; },
        [&](QDialog* dialog) {
            if (auto* box = qobject_cast<QMessageBox*>(dialog)) {
                ++warnings;
                if (cancelWarning) {
                    clickPromptButton(box, QMessageBox::Cancel);
                }
                else {
                    clickSaveAsWarning(box);
                }
                return;
            }
            auto* file = qobject_cast<QFileDialog*>(dialog);
            if (!file) {
                ADD_FAILURE() << "Expected older-version warning or Save As";
                dialog->reject();
                return;
            }
            ++saveAsDecisions;
            dialog->reject();
        }
    );

    EXPECT_FALSE(gui->save());
    cancelWarning = true;
    EXPECT_FALSE(gui->save());

    EXPECT_EQ(warnings, 2);
    EXPECT_EQ(saveAsDecisions, 1);
    EXPECT_TRUE(savedPaths.empty());
    EXPECT_EQ(document->FileName.getStrValue(), fileName);
}

TEST_F(CloseAllDocumentsTest, asynchronousSaveAsResumesOrdinaryCloseAll)
{
    auto* document = createDocument("RepreflightAsyncSaveAs");
    ASSERT_NE(document, nullptr);
    ASSERT_NE(document->executionLane(), nullptr);
    modifyDocument(document);
    document->purgeTouched();
    const auto name = std::string(document->getName());
    const auto path = directory.filePath("repreflight-async-save-as.FCStd");
    int saveAsDecisions = 0;
    SavePromptHandler prompt(
        [](int, QMessageBox* box) { box->button(QMessageBox::Save)->click(); },
        [&](QDialog* dialog) {
            auto* file = qobject_cast<QFileDialog*>(dialog);
            if (!file) {
                ADD_FAILURE() << "Expected Save As";
                dialog->reject();
                return;
            }
            ++saveAsDecisions;
            file->selectFile(path);
            dialog->accept();
        });

    QEventLoop completion;
    const fastsignals::scoped_connection closed =
        App::GetApplication().signalDeletedDocument.connect([&] { completion.quit(); });
    runCloseAll();
    if (App::GetApplication().getDocument(name.c_str())) {
        QTimer::singleShot(tests::scaledTimeout(std::chrono::seconds(30)), &completion, &QEventLoop::quit);
        completion.exec();
    }

    EXPECT_EQ(prompt.prompts, 1);
    EXPECT_EQ(saveAsDecisions, 1);
    EXPECT_TRUE(QFileInfo::exists(path));
    EXPECT_EQ(App::GetApplication().getDocument(name.c_str()), nullptr);
    EXPECT_TRUE(window->isVisible());
}

TEST_F(CloseAllDocumentsTest, asynchronousSavedDocumentResumesOrdinaryCloseAll)
{
    auto* document = createDocument("RepreflightAsyncSaved");
    ASSERT_NE(document, nullptr);
    ASSERT_NE(document->executionLane(), nullptr);
    saveBaseline(document);
    modifyDocument(document);
    document->purgeTouched();
    const auto name = std::string(document->getName());
    SavePromptHandler prompt([](int, QMessageBox* box) {
        box->button(QMessageBox::Save)->click();
    });

    class CloseRequestObserver final: public QObject
    {
    public:
        bool observed {false};

    protected:
        bool eventFilter(QObject*, QEvent* event) override
        {
            if (event->type() != QEvent::Close) {
                return false;
            }
            observed = true;
            event->ignore();
            return true;
        }
    } observer;
    window->installEventFilter(&observer);
    const auto cleanup = qScopeGuard([&] { window->removeEventFilter(&observer); });

    QEventLoop completion;
    const fastsignals::scoped_connection closed =
        App::GetApplication().signalDeletedDocument.connect([&] { completion.quit(); });
    runCloseAll();
    if (App::GetApplication().getDocument(name.c_str())) {
        QTimer::singleShot(tests::scaledTimeout(std::chrono::seconds(30)), &completion, &QEventLoop::quit);
        completion.exec();
    }

    EXPECT_EQ(prompt.prompts, 1);
    EXPECT_FALSE(observer.observed);
    EXPECT_EQ(App::GetApplication().getDocument(name.c_str()), nullptr);
    EXPECT_TRUE(window->isVisible());
}

TEST_F(CloseAllDocumentsTest, asynchronousSaveAsResumesApplicationClose)
{
    auto* document = createDocument("RepreflightAsyncApplicationSaveAs");
    ASSERT_NE(document, nullptr);
    ASSERT_NE(document->executionLane(), nullptr);
    modifyDocument(document);
    document->purgeTouched();
    const auto name = std::string(document->getName());
    const auto path = directory.filePath("repreflight-async-application-save-as.FCStd");
    int saveAsDecisions = 0;
    SavePromptHandler prompt(
        [](int, QMessageBox* box) { box->button(QMessageBox::Save)->click(); },
        [&](QDialog* dialog) {
            auto* file = qobject_cast<QFileDialog*>(dialog);
            if (!file) {
                ADD_FAILURE() << "Expected Save As";
                dialog->reject();
                return;
            }
            ++saveAsDecisions;
            file->selectFile(path);
            dialog->accept();
        });

    QEventLoop completion;
    class CloseRequestObserver final: public QObject
    {
    public:
        explicit CloseRequestObserver(QEventLoop& loop): completion(loop) {}
        bool observed {false};

    protected:
        bool eventFilter(QObject*, QEvent* event) override
        {
            if (event->type() != QEvent::Close) {
                return false;
            }
            observed = true;
            event->ignore();
            completion.quit();
            return true;
        }

    private:
        QEventLoop& completion;
    } observer(completion);
    window->installEventFilter(&observer);
    const auto cleanup = qScopeGuard([&] {
        window->removeEventFilter(&observer);
        if (auto* remaining = App::GetApplication().getDocument(name.c_str())) {
            if (auto* gui = Gui::Application::Instance->getDocument(remaining)) {
                gui->cancelPendingLaneClose(Gui::Document::PendingLaneCloseKind::Application);
            }
        }
    });

    EXPECT_FALSE(window->closeAllDocuments(false));
    if (!observer.observed) {
        QTimer::singleShot(tests::scaledTimeout(std::chrono::seconds(30)), &completion, &QEventLoop::quit);
        completion.exec();
    }

    EXPECT_EQ(prompt.prompts, 1);
    EXPECT_EQ(saveAsDecisions, 1);
    EXPECT_TRUE(QFileInfo::exists(path));
    EXPECT_TRUE(observer.observed);
    EXPECT_TRUE(window->isVisible());
    auto* remaining = App::GetApplication().getDocument(name.c_str());
    ASSERT_NE(remaining, nullptr);
    auto* gui = Gui::Application::Instance->getDocument(remaining);
    ASSERT_NE(gui, nullptr);
    EXPECT_FALSE(gui->isPendingLaneClose());
    EXPECT_FALSE(gui->isModified());
}

TEST_F(CloseAllDocumentsTest, cancelledSaveAsShowsAggregateDecision)
{
    auto* document = createSynchronousDocument("RepreflightSaveAsCancel");
    ASSERT_NE(document, nullptr);
    int failedSaveDecisions = 0;
    SavePromptHandler prompt(
        [](int, QMessageBox* box) { box->button(QMessageBox::Save)->click(); },
        [&](QDialog* dialog) {
            if (auto* file = qobject_cast<QFileDialog*>(dialog)) {
                file->reject();
                return;
            }
            auto* box = qobject_cast<QMessageBox*>(dialog);
            if (!box || box->standardButtons() != (QMessageBox::Discard | QMessageBox::Cancel)) {
                ADD_FAILURE() << "Expected the aggregate failed-save decision";
                dialog->reject();
                return;
            }
            ++failedSaveDecisions;
            clickPromptButton(box, QMessageBox::Discard);
        }
    );

    runCloseAll();

    EXPECT_EQ(prompt.prompts, 1);
    EXPECT_EQ(failedSaveDecisions, 1);
    EXPECT_TRUE(App::GetApplication().getDocuments().empty());
}

TEST_F(CloseAllDocumentsTest, aggregateFailedSaveDecisionRechecksNewDocument)
{
    auto* original = createSynchronousDocument("RepreflightAggregate");
    ASSERT_NE(original, nullptr);
    const std::string originalName = original->getName();
    std::string createdName;
    int failedSaveDecisions = 0;
    SavePromptHandler prompt(
        [&](int index, QMessageBox* box) {
            if (index == 1) {
                box->button(QMessageBox::Save)->click();
                return;
            }
            EXPECT_EQ(index, 2);
            EXPECT_TRUE(box->text().contains(QString::fromStdString(createdName)));
            clickPromptButton(box, QMessageBox::Cancel);
        },
        [&](QDialog* dialog) {
            if (auto* file = qobject_cast<QFileDialog*>(dialog)) {
                file->reject();
                return;
            }
            auto* box = qobject_cast<QMessageBox*>(dialog);
            if (!box || box->standardButtons() != (QMessageBox::Discard | QMessageBox::Cancel)) {
                ADD_FAILURE() << "Expected the aggregate failed-save decision";
                dialog->reject();
                return;
            }
            ++failedSaveDecisions;
            auto* created = createDocument("RepreflightAggregateCreated");
            if (created) {
                createdName = created->getName();
                modifyDocument(created);
            }
            clickPromptButton(box, QMessageBox::Discard);
        }
    );

    runCloseAll();

    EXPECT_EQ(prompt.prompts, 2);
    EXPECT_EQ(failedSaveDecisions, 1);
    ASSERT_EQ(App::GetApplication().getDocuments().size(), 2u);
    expectModified(originalName);
    expectModified(createdName);
}

TEST_F(CloseAllDocumentsTest, documentCreatedDuringSynchronousSaveIsRechecked)
{
    auto* document = createSynchronousDocument("RepreflightSaveCreates");
    ASSERT_NE(document, nullptr);
    saveBaseline(document);
    document->getObject("UnsavedFeature")->Label.setValue("edit saved by close");
    std::string createdName;
    bool createdDuringSave = false;
    fastsignals::scoped_connection createDuringSave = document->signalSaveDocument.connect(
        [&](Base::Writer&) {
            createdDuringSave = true;
            if (auto* created = createDocument("RepreflightSaveCreatedNow")) {
                createdName = created->getName();
                modifyDocument(created);
            }
        }
    );

    SavePromptHandler prompt(
        [&](int index, QMessageBox* box) {
            if (index == 1) {
                box->button(QMessageBox::Save)->click();
                return;
            }
            EXPECT_EQ(index, 2);
            EXPECT_TRUE(box->text().contains(QString::fromStdString(createdName)));
            clickPromptButton(box, QMessageBox::Cancel);
        },
        [](QDialog* dialog) {
            ADD_FAILURE() << "Unexpected modal dialog during save";
            dialog->reject();
        }
    );

    runCloseAll();

    EXPECT_TRUE(createdDuringSave);
    EXPECT_EQ(prompt.prompts, 2);
    ASSERT_EQ(App::GetApplication().getDocuments().size(), 2u);
    EXPECT_FALSE(Gui::Application::Instance->getDocument(document)->isModified());
    expectModified(createdName);
}

TEST_F(CloseAllDocumentsTest, quitRepreflightsDocumentCreatedByPassiveView)
{
    std::string createdName;
    bool callbackRan = false;
    PassiveCloseCallback passive([&] {
        callbackRan = true;
        if (auto* created = createDocument("RepreflightQuitCreated")) {
            createdName = created->getName();
            modifyDocument(created);
        }
    });

    SavePromptHandler prompt([&](int index, QMessageBox* box) {
        EXPECT_EQ(index, 1);
        EXPECT_TRUE(box->text().contains(QString::fromStdString(createdName)));
        clickPromptButton(box, QMessageBox::Cancel);
    });

    QCloseEvent event;
    Gui::Application::Instance->tryClose(&event);

    EXPECT_TRUE(callbackRan);
    EXPECT_FALSE(event.isAccepted());
    EXPECT_EQ(prompt.prompts, 1);
    ASSERT_EQ(App::GetApplication().getDocuments().size(), 1u);
    expectModified(createdName);
}

TEST_F(CloseAllDocumentsTest, quitRefusalKeepsRecoverySchedulableAndLaterCloseSucceeds)
{
    auto& recovery = Gui::AutoSaver::instance()->recoveryWrites();
    ASSERT_TRUE(recovery.isAccepting());
    auto* first = createDocument("CloseAdmissionFirst", false);
    auto* later = createDocument("zzCloseAdmissionLater", false);
    ASSERT_NE(first, nullptr);
    ASSERT_NE(later, nullptr);
    const std::string firstName = first->getName();
    const std::string laterName = later->getName();
    ASSERT_LT(firstName, laterName);
    Gui::Application::Instance->getDocument(first)->setModified(false);
    Gui::Application::Instance->getDocument(later)->setModified(false);
    ASSERT_TRUE(first->canWriteRecoverySnapshot());
    const auto firstIdentity = first->collaborationIdentity();
    const auto laterIdentity = later->collaborationIdentity();

    // Keep callbacks and the worker safe even if an assertion fails.
    const auto cleanup = qScopeGuard([&] {
        auto* current = App::GetApplication().getDocument(firstName.c_str());
        if (!current) {
            return;
        }
        Gui::AutoSaver::instance()->cancelRecoveryWrite(*current);
        const auto deadline = std::chrono::steady_clock::now()
            + tests::scaledTimeout(std::chrono::seconds(10));
        while (current->executionLane() && !current->executionLane()->isIdle()
               && std::chrono::steady_clock::now() < deadline) {
            QCoreApplication::processEvents(QEventLoop::AllEvents);
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        current = App::GetApplication().getDocument(firstName.c_str());
        if (!current || !current->executionLane()) {
            return;
        }
        auto lane = current->executionLane()->shared_from_this();
        if (lane->isClosingOrShuttingDown()) {
            return;
        }
        std::future<void> released;
        try {
            released = lane->postToOwner([] {});
        }
        catch (const App::DocumentWouldBlock&) {
            return;
        }
        while (!lane->isClosingOrShuttingDown()
               && released.wait_for(std::chrono::seconds(0)) != std::future_status::ready
               && std::chrono::steady_clock::now() < deadline) {
            QCoreApplication::processEvents(QEventLoop::AllEvents);
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    });

    {
        auto gate = App::propertyLinkLifetimeGate(later->collaborationService()).lock();
        ASSERT_TRUE(gate);
        auto pin = App::propertyLinkPinLifetimeGate(gate);
        ASSERT_TRUE(pin);
        QCloseEvent event;
        Gui::Application::Instance->tryClose(&event);
        EXPECT_FALSE(event.isAccepted());
        EXPECT_FALSE(Gui::Application::Instance->isClosing());
        ASSERT_EQ(App::GetApplication().getDocument(firstName.c_str()), first);
        ASSERT_EQ(App::GetApplication().getDocument(laterName.c_str()), later);
        EXPECT_EQ(first->collaborationIdentity(), firstIdentity);
        EXPECT_EQ(later->collaborationIdentity(), laterIdentity);
        ASSERT_TRUE(recovery.isAccepting());

        struct Completion { bool finished {false}; bool written {false}; std::exception_ptr error; };
        auto completion = std::make_shared<Completion>();
        QEventLoop loop;
        QPointer<QEventLoop> guardedLoop(&loop);
        ASSERT_TRUE(Gui::scheduleRecoverySnapshotWrite(*first, {}, [completion, guardedLoop](bool written, std::exception_ptr error) {
            completion->finished = true;
            completion->written = written;
            completion->error = error;
            if (guardedLoop) {
                guardedLoop->quit();
            }
        }));
        QTimer::singleShot(tests::scaledTimeout(std::chrono::seconds(10)), &loop, &QEventLoop::quit);
        loop.exec();
        ASSERT_TRUE(completion->finished);
        EXPECT_EQ(completion->error, nullptr);
        EXPECT_TRUE(completion->written);
    }

    EXPECT_TRUE(window->closeAllDocuments());
    EXPECT_EQ(App::GetApplication().getDocument(firstName.c_str()), nullptr);
    EXPECT_EQ(App::GetApplication().getDocument(laterName.c_str()), nullptr);
}

TEST_F(CloseAllDocumentsTest, nonInteractiveSessionRefusalKeepsDocumentAndRecoveryAvailable)
{
    auto* document = createDocument("SessionCloseBusy", false);
    ASSERT_NE(document, nullptr);
    const std::string name = document->getName();
    const auto identity = document->collaborationIdentity();
    auto* guiDocument = Gui::Application::Instance->getDocument(document);
    ASSERT_NE(guiDocument, nullptr);
    // A noninteractive session must not ask about unsaved model changes.
    modifyDocument(document);
    auto& recovery = Gui::AutoSaver::instance()->recoveryWrites();
    ASSERT_TRUE(recovery.isAccepting());
    {
        auto gate = App::propertyLinkLifetimeGate(document->collaborationService()).lock();
        ASSERT_TRUE(gate);
        auto pin = App::propertyLinkPinLifetimeGate(gate);
        ASSERT_TRUE(pin);
        SavePromptHandler noDialogs({}, [](QDialog* dialog) {
            ADD_FAILURE() << "Unexpected dialog during noninteractive close";
            dialog->reject();
        });
        EXPECT_FALSE(window->closeForNonInteractiveSession());
        EXPECT_FALSE(Gui::Application::Instance->isClosing());
        EXPECT_EQ(App::GetApplication().getDocument(name.c_str()), document);
        EXPECT_EQ(document->collaborationIdentity(), identity);
        EXPECT_TRUE(guiDocument->isModified());
        EXPECT_TRUE(recovery.isAccepting());
        EXPECT_TRUE(window->isVisible());
        EXPECT_EQ(noDialogs.prompts, 0);
    }
    // A later interactive close can honor the user's save decision.
    SavePromptHandler discard([&](int, QMessageBox* box) {
        clickPromptButton(box, QMessageBox::Discard);
    });
    EXPECT_TRUE(window->closeAllDocuments());
    EXPECT_EQ(discard.prompts, 1);
    EXPECT_EQ(App::GetApplication().getDocument(name.c_str()), nullptr);
}

TEST_F(CloseAllDocumentsTest, nonInteractiveSessionRefusesModifiedPassiveEditor)
{
    auto* editor = new Gui::TextEdit;
    QPointer<Gui::EditorView> view = new Gui::EditorView(editor, window);
    const auto cleanup = qScopeGuard([view] {
        delete view.data();
    });

    ASSERT_FALSE(editor->document()->isModified());
    {
        // A later passive veto keeps the application open while verifying that
        // the clean editor allows noninteractive preflight to reach it.
        class VetoView: public Gui::MDIView
        {
        public:
            VetoView() : Gui::MDIView(nullptr, nullptr) {}
            bool canClose() override { ++calls; return false; }
            int calls {0};
        } veto;
        SavePromptHandler noDialogs({});
        EXPECT_FALSE(window->closeForNonInteractiveSession());
        EXPECT_EQ(veto.calls, 1);
        EXPECT_EQ(noDialogs.prompts, 0);
    }
    ASSERT_TRUE(view);

    const QString path = directory.filePath(QStringLiteral("passive-editor.FCMacro"));
    QFile file(path);
    ASSERT_TRUE(file.open(QIODevice::WriteOnly));
    ASSERT_EQ(file.write(QByteArrayLiteral("original")), 8);
    file.close();
    ASSERT_TRUE(view->open(path));
    editor->appendPlainText(QStringLiteral(" modified"));
    ASSERT_TRUE(editor->document()->isModified());

    {
        SavePromptHandler noDialogs({}, [](QDialog* dialog) {
            ADD_FAILURE() << "Unexpected dialog during noninteractive close: "
                          << dialog->windowTitle().toStdString();
            dialog->reject();
        });
        ASSERT_FALSE(window->closeForNonInteractiveSession());
        EXPECT_EQ(noDialogs.prompts, 0);
    }
    ASSERT_TRUE(view);
    EXPECT_TRUE(editor->document()->isModified());
    EXPECT_FALSE(Gui::Application::Instance->isClosing());
    EXPECT_TRUE(window->isVisible());
    ASSERT_TRUE(file.open(QIODevice::ReadOnly));
    EXPECT_EQ(file.readAll(), QByteArrayLiteral("original"));
    file.close();

    int interactivePrompts = 0;
    {
        SavePromptHandler interactive(
            [](int index, QMessageBox* box) {
                ADD_FAILURE() << "Unexpected document save prompt " << index;
                box->reject();
            },
            [&](QDialog* dialog) {
                auto* box = qobject_cast<QMessageBox*>(dialog);
                ASSERT_NE(box, nullptr);
                EXPECT_EQ(box->windowTitle(), QStringLiteral("Unsaved document"));
                ++interactivePrompts;
                clickPromptButton(box, QMessageBox::Cancel);
            }
        );
        ASSERT_FALSE(window->close());
        EXPECT_EQ(interactivePrompts, 1);
    }
    ASSERT_TRUE(view);
    EXPECT_TRUE(editor->document()->isModified());
    EXPECT_FALSE(Gui::Application::Instance->isClosing());
}

TEST_F(CloseAllDocumentsTest, passiveViewVetoRestoresInteractiveCloseAfterSessionRefusal)
{
    auto* document = createDocument("SessionPassiveVeto", false);
    ASSERT_NE(document, nullptr);
    const std::string name = document->getName();
    modifyDocument(document);

    class VetoView: public Gui::MDIView
    {
    public:
        VetoView() : Gui::MDIView(nullptr, nullptr) {}
        bool canClose() override { ++calls; return false; }
        int calls {0};
    };

    {
        VetoView passive;
        SavePromptHandler noDialogs({}, [](QDialog* dialog) {
            ADD_FAILURE() << "Unexpected dialog during noninteractive close";
            dialog->reject();
        });
        EXPECT_FALSE(window->closeForNonInteractiveSession());
        EXPECT_EQ(passive.calls, 1);
        EXPECT_EQ(noDialogs.prompts, 0);
        EXPECT_FALSE(Gui::Application::Instance->isClosing());
        expectModified(name);
        EXPECT_TRUE(window->isVisible());
    }

    // The session-only mode must have been restored after refusal.
    SavePromptHandler cancel([&](int, QMessageBox* box) {
        clickPromptButton(box, QMessageBox::Cancel);
    });
    EXPECT_FALSE(window->close());
    EXPECT_EQ(cancel.prompts, 1);
    EXPECT_FALSE(Gui::Application::Instance->isClosing());
    expectModified(name);
}

namespace
{
constexpr auto terminalCloseChild = "FREECAD_QUIT_ISOLATION_CHILD";

QString terminalCloseTestName()
{
    const auto* test = testing::UnitTest::GetInstance()->current_test_info();
    return QString::fromUtf8(test->test_suite_name()) + QLatin1Char('.')
        + QString::fromUtf8(test->name());
}

bool isTerminalCloseChild()
{
    return qEnvironmentVariable(terminalCloseChild) == terminalCloseTestName();
}

void expectIsolatedTerminalClose()
{
    ASSERT_FALSE(Gui::Application::Instance->isClosing());
    QTemporaryDir userHome;
    ASSERT_TRUE(userHome.isValid());
    const auto name = terminalCloseTestName();
    auto environment = QProcessEnvironment::systemEnvironment();
    for (const auto& key : environment.keys()) {
        if (key.startsWith(QStringLiteral("GTEST_"))) {
            environment.remove(key);
        }
    }
    environment.insert(QString::fromLatin1(terminalCloseChild), name);
    environment.insert(QStringLiteral("FREECAD_USER_HOME"), userHome.path());
    environment.remove(QStringLiteral("FREECAD_USER_DATA"));
    environment.remove(QStringLiteral("FREECAD_USER_TEMP"));

    QProcess child;
    child.setProcessEnvironment(environment);
    child.setProcessChannelMode(QProcess::MergedChannels);
    child.start(QCoreApplication::applicationFilePath(),
                {QStringLiteral("--gtest_filter=") + name, QStringLiteral("--gtest_brief=0"),
                 QStringLiteral("--gtest_color=no")});
    ASSERT_TRUE(child.waitForStarted(30000)) << child.errorString().toStdString();
    if (!child.waitForFinished(
        static_cast<int>(tests::scaledTimeout(std::chrono::seconds(120)).count()))) {
        child.kill();
        child.waitForFinished(10000);
        FAIL() << "Terminal close child timed out\n" << child.readAll().constData();
    }
    const auto output = child.readAll();
    ASSERT_EQ(child.exitStatus(), QProcess::NormalExit) << output.constData();
    ASSERT_EQ(child.exitCode(), 0) << output.constData();
    EXPECT_TRUE(output.contains(QByteArray("[       OK ] ") + name.toUtf8()))
        << output.constData();
    EXPECT_TRUE(output.contains("[  PASSED  ] 1 test.")) << output.constData();
    EXPECT_FALSE(Gui::Application::Instance->isClosing());
}
}  // namespace

TEST_F(CloseAllDocumentsTest, nonInteractiveSessionClosesDocumentsWithoutSaveDialog)
{
    if (!isTerminalCloseChild()) {
        expectIsolatedTerminalClose();
        return;
    }
    auto* document = createDocument("SessionCloseAccepted", false);
    ASSERT_NE(document, nullptr);
    const std::string name = document->getName();
    modifyDocument(document);
    SavePromptHandler noDialogs({}, [](QDialog* dialog) {
        ADD_FAILURE() << "Unexpected dialog during noninteractive close";
        dialog->reject();
    });
    EXPECT_TRUE(window->closeForNonInteractiveSession());
    EXPECT_EQ(noDialogs.prompts, 0);
    EXPECT_EQ(App::GetApplication().getDocument(name.c_str()), nullptr);
    EXPECT_TRUE(Gui::Application::Instance->isClosing());
}

TEST_F(CloseAllDocumentsTest, quitAcceptsStablePassiveViewSet)
{
    // An accepted close leaves the GUI singleton in its terminal state.
    if (!isTerminalCloseChild()) {
        expectIsolatedTerminalClose();
        return;
    }
    bool callbackRan = false;
    PassiveCloseCallback passive([&] { callbackRan = true; });

    QCloseEvent event;
    Gui::Application::Instance->tryClose(&event);

    EXPECT_TRUE(callbackRan);
    EXPECT_TRUE(event.isAccepted());
    EXPECT_TRUE(App::GetApplication().getDocuments().empty());
}

TEST_F(CloseAllDocumentsTest, quitCachedDecisionHonorsCloseVetoFromPassiveView)
{
    auto* document = createSynchronousDocument("RepreflightQuitVeto");
    ASSERT_NE(document, nullptr);
    saveBaseline(document);
    modifyDocument(document);
    const std::string name = document->getName();

    bool callbackRan = false;
    PassiveCloseCallback passive([&] {
        callbackRan = true;
        auto* live = App::GetApplication().getDocument(name.c_str());
        EXPECT_NE(live, nullptr);
        if (live) {
            live->setClosable(false);
        }
    });

    int warnings = 0;
    SavePromptHandler prompt(
        [&](int index, QMessageBox* box) {
            EXPECT_EQ(index, 1);
            EXPECT_TRUE(box->text().contains(QString::fromStdString(name)));
            clickPromptButton(box, QMessageBox::Discard);
        },
        [&](QDialog* dialog) {
            auto* box = qobject_cast<QMessageBox*>(dialog);
            if (!box) {
                ADD_FAILURE() << "Expected the not-closable warning";
                dialog->reject();
                return;
            }
            ++warnings;
            box->accept();
        }
    );

    QCloseEvent event;
    Gui::Application::Instance->tryClose(&event);

    EXPECT_TRUE(callbackRan);
    EXPECT_FALSE(event.isAccepted());
    EXPECT_EQ(prompt.prompts, 1);
    EXPECT_EQ(warnings, 1);
    auto* live = App::GetApplication().getDocument(name.c_str());
    ASSERT_NE(live, nullptr);
    expectModified(name);
    live->setClosable(true);
}

TEST_F(CloseAllDocumentsTest, removedDocumentDuringPromptRechecksEmptySet)
{
    auto* document = createDocument("RepreflightRemoved");
    ASSERT_NE(document, nullptr);
    const std::string name = document->getName();
    modifyDocument(document);

    SavePromptHandler prompt([&](int index, QMessageBox* box) {
        EXPECT_EQ(index, 1);
        EXPECT_TRUE(App::GetApplication().closeDocument(name.c_str()));
        clickPromptButton(box, QMessageBox::Discard);
    });

    runCloseAll();

    EXPECT_EQ(prompt.prompts, 1);
    EXPECT_TRUE(App::GetApplication().getDocuments().empty());
}

TEST_F(CloseAllDocumentsTest, saveAsRechecksDocumentCreatedDuringDecision)
{
    auto* document = createSynchronousDocument("RepreflightSaveAsCreated");
    ASSERT_NE(document, nullptr);
    const auto path = directory.filePath("repreflight-save-as-created.FCStd");
    std::string createdName;
    SavePromptHandler prompt(
        [&](int index, QMessageBox* box) {
            if (index == 1) {
                auto* created = createDocument("RepreflightSaveAsCreatedNow");
                if (created) {
                    createdName = created->getName();
                    modifyDocument(created);
                }
                box->button(QMessageBox::Save)->click();
                return;
            }
            EXPECT_EQ(index, 2);
            EXPECT_TRUE(box->text().contains(QString::fromStdString(createdName)));
            clickPromptButton(box, QMessageBox::Cancel);
        },
        [&](QDialog* dialog) {
            auto* file = qobject_cast<QFileDialog*>(dialog);
            if (!file) {
                ADD_FAILURE() << "Expected Save As";
                dialog->reject();
                return;
            }
            file->selectFile(path);
            dialog->accept();
        }
    );

    runCloseAll();

    EXPECT_EQ(prompt.prompts, 2);
    ASSERT_EQ(App::GetApplication().getDocuments().size(), 2u);
    EXPECT_FALSE(Gui::Application::Instance->getDocument(document)->isModified());
    expectModified(createdName);
}

TEST_F(CloseAllDocumentsTest, saveAsRechecksDocumentCreatedDuringFileDialog)
{
    auto* document = createSynchronousDocument("RepreflightSaveAsDialog");
    ASSERT_NE(document, nullptr);
    const auto path = directory.filePath("repreflight-save-as-dialog.FCStd");
    std::string createdName;
    SavePromptHandler prompt(
        [&](int index, QMessageBox* box) {
            if (index == 1) {
                box->button(QMessageBox::Save)->click();
                return;
            }
            EXPECT_EQ(index, 2);
            EXPECT_TRUE(box->text().contains(QString::fromStdString(createdName)));
            clickPromptButton(box, QMessageBox::Cancel);
        },
        [&](QDialog* dialog) {
            auto* file = qobject_cast<QFileDialog*>(dialog);
            if (!file) {
                ADD_FAILURE() << "Expected Save As";
                dialog->reject();
                return;
            }
            auto* created = createDocument("RepreflightSaveAsDialogNow");
            if (created) {
                createdName = created->getName();
                modifyDocument(created);
            }
            file->selectFile(path);
            dialog->accept();
        }
    );

    runCloseAll();

    EXPECT_EQ(prompt.prompts, 2);
    ASSERT_EQ(App::GetApplication().getDocuments().size(), 2u);
    EXPECT_FALSE(Gui::Application::Instance->getDocument(document)->isModified());
    expectModified(createdName);
}

TEST_F(CloseAllDocumentsTest, aggregateFailedSaveCancelKeepsDocuments)
{
    auto* document = createSynchronousDocument("RepreflightAggregateCancel");
    ASSERT_NE(document, nullptr);
    const std::string name = document->getName();
    int failedSaveDecisions = 0;
    SavePromptHandler prompt(
        [&](int, QMessageBox* box) { box->button(QMessageBox::Save)->click(); },
        [&](QDialog* dialog) {
            if (auto* file = qobject_cast<QFileDialog*>(dialog)) {
                file->reject();
                return;
            }
            auto* box = qobject_cast<QMessageBox*>(dialog);
            if (!box || box->standardButtons() != (QMessageBox::Discard | QMessageBox::Cancel)) {
                ADD_FAILURE() << "Expected the aggregate failed-save decision";
                dialog->reject();
                return;
            }
            ++failedSaveDecisions;
            clickPromptButton(box, QMessageBox::Cancel);
        }
    );

    runCloseAll();

    EXPECT_EQ(prompt.prompts, 1);
    EXPECT_EQ(failedSaveDecisions, 1);
    EXPECT_NE(App::GetApplication().getDocument(name.c_str()), nullptr);
    Gui::Application::Instance->getDocument(document)->setModified(false);
}

TEST_F(CloseAllDocumentsTest, nestedCloseAllInsideSavePromptIsRefusedBeforeAnyEffect)
{
    auto* first = createSynchronousDocument("NestedAdmissionFirst");
    ASSERT_NE(first, nullptr);
    auto* second = createSynchronousDocument("NestedAdmissionSecond");
    ASSERT_NE(second, nullptr);
    window->setActiveWindow(Gui::Application::Instance->getDocument(first)->getActiveView());

    int promptsAfterNested = -1;
    SavePromptHandler* promptHandler = nullptr;
    SavePromptHandler prompt([&](int index, QMessageBox* box) {
        if (index == 1) {
            // The standard command is invoked from inside the first prompt.
            runCloseAll();
            promptsAfterNested = promptHandler->prompts;
        }
        clickPromptButton(box, QMessageBox::Discard);
    });
    promptHandler = &prompt;

    runCloseAll();

    // The nested call neither prompted nor saved, and the outer call finished.
    EXPECT_EQ(promptsAfterNested, 1);
    EXPECT_EQ(prompt.prompts, 2);
    EXPECT_TRUE(App::GetApplication().getDocuments().empty());
}

TEST_F(CloseAllDocumentsTest, saveFinishedDuringLaterPromptResumesCloseAll)
{
    auto* first = createDocument("ResumeDeferredFirst");
    ASSERT_NE(first, nullptr);
    ASSERT_NE(first->executionLane(), nullptr);
    saveBaseline(first);
    modifyDocument(first);
    first->purgeTouched();
    auto* second = createSynchronousDocument("ResumeDeferredSecond");
    ASSERT_NE(second, nullptr);
    window->setActiveWindow(Gui::Application::Instance->getDocument(first)->getActiveView());
    ASSERT_EQ(window->activeWindow()->getAppDocument(), first);

    // The save of the first document finishes while the prompt of the second
    // document is open. The event itself is the gate, no waiting by time.
    bool resumeDeferred = false;
    QEventLoop deferred;
    const auto connection = QObject::connect(
        window, &Gui::MainWindow::closeResumeDeferred, &deferred, [&] {
            resumeDeferred = true;
            deferred.quit();
        });
    SavePromptHandler prompt([&](int index, QMessageBox* box) {
        if (index == 1) {
            clickPromptButton(box, QMessageBox::Save);
            return;
        }
        if (!resumeDeferred) {
            QTimer::singleShot(tests::scaledTimeout(std::chrono::seconds(30)), &deferred, &QEventLoop::quit);
            deferred.exec();
        }
        EXPECT_TRUE(resumeDeferred);
        clickPromptButton(box, QMessageBox::Discard);
    });

    runCloseAll();

    EXPECT_EQ(prompt.prompts, 2);
    EXPECT_TRUE(App::GetApplication().getDocuments().empty());
    QObject::disconnect(connection);
}

TEST_F(CloseAllDocumentsTest, failedSaveDuringLaterPromptKeepsDocumentsWithoutRepeat)
{
    auto* first = createDocument("ResumeFailedFirst");
    ASSERT_NE(first, nullptr);
    ASSERT_NE(first->executionLane(), nullptr);
    const QString folder = directory.filePath("resume-failed");
    ASSERT_TRUE(QDir().mkpath(folder));
    const auto path = folder + QStringLiteral("/first.FCStd");
    ASSERT_TRUE(first->saveAsWithOutcome(path.toUtf8().constData(), false).succeeded());
    modifyDocument(first);
    first->purgeTouched();
    // A file in the place of the folder makes the save fail for every user.
    ASSERT_TRUE(QDir(folder).removeRecursively());
    QFile blocker(folder);
    ASSERT_TRUE(blocker.open(QIODevice::WriteOnly));
    ASSERT_EQ(blocker.write("block"), 5);
    blocker.close();
    auto* second = createSynchronousDocument("ResumeFailedSecond");
    ASSERT_NE(second, nullptr);
    window->setActiveWindow(Gui::Application::Instance->getDocument(first)->getActiveView());
    ASSERT_EQ(window->activeWindow()->getAppDocument(), first);

    // A failed save asks no resume: the close request ends without a repeat pass.
    bool resumeDeferred = false;
    const auto connection = QObject::connect(
        window, &Gui::MainWindow::closeResumeDeferred, window, [&] { resumeDeferred = true; });
    int failureDialogs = 0;
    QEventLoop failure;
    SavePromptHandler prompt(
        [&](int index, QMessageBox* box) {
            if (index == 1) {
                clickPromptButton(box, QMessageBox::Save);
                return;
            }
            if (failureDialogs == 0) {
                QTimer::singleShot(tests::scaledTimeout(std::chrono::seconds(30)), &failure, &QEventLoop::quit);
                failure.exec();
            }
            clickPromptButton(box, QMessageBox::Discard);
        },
        [&](QDialog* dialog) {
            auto* box = qobject_cast<QMessageBox*>(dialog);
            if (!box || box->standardButtons() != (QMessageBox::Discard | QMessageBox::Cancel)) {
                ADD_FAILURE() << "Expected the Save failed dialog";
                dialog->reject();
            }
            else {
                ++failureDialogs;
                clickPromptButton(box, QMessageBox::Cancel);
            }
            failure.quit();
        });

    runCloseAll();

    EXPECT_EQ(failureDialogs, 1);
    EXPECT_EQ(prompt.prompts, 2);
    EXPECT_FALSE(resumeDeferred);
    EXPECT_EQ(App::GetApplication().getDocuments().size(), 2u);
    QObject::disconnect(connection);
}

TEST_F(CloseAllDocumentsTest, failedSaveIsAskedAgainWhenAnotherSaveResumes)
{
    auto* first = createDocument("ResumeFailedAgainFirst");
    ASSERT_NE(first, nullptr);
    ASSERT_NE(first->executionLane(), nullptr);
    const QString folder = directory.filePath("resume-failed-again");
    ASSERT_TRUE(QDir().mkpath(folder));
    const auto path = folder + QStringLiteral("/first.FCStd");
    ASSERT_TRUE(first->saveAsWithOutcome(path.toUtf8().constData(), false).succeeded());
    modifyDocument(first);
    first->purgeTouched();
    // A file in the place of the folder makes the save fail for every user.
    ASSERT_TRUE(QDir(folder).removeRecursively());
    QFile blocker(folder);
    ASSERT_TRUE(blocker.open(QIODevice::WriteOnly));
    ASSERT_EQ(blocker.write("block"), 5);
    blocker.close();
    for (const char* prefix : {"ResumeFailedAgainSecond", "ResumeFailedAgainThird"}) {
        auto* document = createDocument(prefix);
        ASSERT_NE(document, nullptr);
        ASSERT_NE(document->executionLane(), nullptr);
        saveBaseline(document);
        modifyDocument(document);
        document->purgeTouched();
    }
    window->setActiveWindow(Gui::Application::Instance->getDocument(first)->getActiveView());
    ASSERT_EQ(window->activeWindow()->getAppDocument(), first);

    QEventLoop wait;
    const auto waitUntil = [&wait](const bool& reached) {
        if (!reached) {
            QTimer::singleShot(tests::scaledTimeout(std::chrono::seconds(30)), &wait, &QEventLoop::quit);
            wait.exec();
        }
        EXPECT_TRUE(reached);
    };
    bool resumeDeferred = false;
    const auto connection
        = QObject::connect(window, &Gui::MainWindow::closeResumeDeferred, window, [&] {
              resumeDeferred = true;
              wait.quit();
          });
    bool failureAnswered = false;
    int failureDialogs = 0;
    SavePromptHandler prompt(
        [&](int index, QMessageBox* box) {
            switch (index) {
                case 1:
                    clickPromptButton(box, QMessageBox::Save);
                    break;
                case 2:
                    waitUntil(failureAnswered);
                    clickPromptButton(box, QMessageBox::Save);
                    break;
                case 3:
                    waitUntil(resumeDeferred);
                    clickPromptButton(box, QMessageBox::Discard);
                    break;
                default:
                    // The first document still has unsaved changes.
                    clickPromptButton(box, QMessageBox::Cancel);
                    break;
            }
        },
        [&](QDialog* dialog) {
            auto* box = qobject_cast<QMessageBox*>(dialog);
            if (!box || box->standardButtons() != (QMessageBox::Discard | QMessageBox::Cancel)) {
                ADD_FAILURE() << "Expected the Save failed dialog";
                dialog->reject();
            }
            else {
                ++failureDialogs;
                clickPromptButton(box, QMessageBox::Cancel);
            }
            failureAnswered = true;
            wait.quit();
        });

    runCloseAll();

    EXPECT_EQ(failureDialogs, 1);
    EXPECT_TRUE(resumeDeferred);
    EXPECT_EQ(prompt.prompts, 4);
    EXPECT_EQ(App::GetApplication().getDocuments().size(), 3u);
    QObject::disconnect(connection);
}

TEST_F(CloseAllDocumentsTest, asynchronousSaveKeepsEarlierDiscardDecision)
{
    auto* first = createSynchronousDocument("AsyncRetryDiscardFirst");
    ASSERT_NE(first, nullptr);
    auto* second = createDocument("AsyncRetryDiscardSecond");
    ASSERT_NE(second, nullptr);
    ASSERT_NE(second->executionLane(), nullptr);
    saveBaseline(second);
    modifyDocument(second);
    second->purgeTouched();
    window->setActiveWindow(Gui::Application::Instance->getDocument(first)->getActiveView());
    ASSERT_EQ(window->activeWindow()->getAppDocument(), first);

    // Discard the first document, accept an asynchronous save of the second.
    // Any further prompt (the first document asked again) is discarded so the
    // test ends, and is counted.
    SavePromptHandler prompt([&](int index, QMessageBox* box) {
        clickPromptButton(box, index == 2 ? QMessageBox::Save : QMessageBox::Discard);
    });

    int closedDocuments = 0;
    QEventLoop completion;
    const fastsignals::scoped_connection closed =
        App::GetApplication().signalDeletedDocument.connect([&] {
            if (++closedDocuments == 2) {
                completion.quit();
            }
        });
    runCloseAll();
    if (App::GetApplication().getDocuments().size() > 0 && closedDocuments < 2) {
        QTimer::singleShot(tests::scaledTimeout(std::chrono::seconds(30)), &completion, &QEventLoop::quit);
        completion.exec();
    }

    EXPECT_EQ(prompt.prompts, 2);
    EXPECT_TRUE(App::GetApplication().getDocuments().empty());
}

TEST_F(CloseAllDocumentsTest, decisionsSurviveTwoAsynchronousSaves)
{
    auto* discarded = createSynchronousDocument("RetainDiscarded");
    ASSERT_NE(discarded, nullptr);
    auto* firstSaved = createDocument("RetainSavedFirst");
    ASSERT_NE(firstSaved, nullptr);
    auto* secondSaved = createDocument("RetainSavedSecond");
    ASSERT_NE(secondSaved, nullptr);
    for (auto* document : {firstSaved, secondSaved}) {
        ASSERT_NE(document->executionLane(), nullptr);
        saveBaseline(document);
        modifyDocument(document);
        document->purgeTouched();
    }
    window->setActiveWindow(Gui::Application::Instance->getDocument(discarded)->getActiveView());
    ASSERT_EQ(window->activeWindow()->getAppDocument(), discarded);

    // The resume of the first finished save finds the other save still
    // pending, so the decisions are kept again for the second resume.
    SavePromptHandler prompt([&](int index, QMessageBox* box) {
        clickPromptButton(box, index == 1 ? QMessageBox::Discard : QMessageBox::Save);
    });

    int closedDocuments = 0;
    QEventLoop completion;
    const fastsignals::scoped_connection closed =
        App::GetApplication().signalDeletedDocument.connect([&] {
            if (++closedDocuments == 3) {
                completion.quit();
            }
        });
    runCloseAll();
    if (closedDocuments < 3) {
        QTimer::singleShot(tests::scaledTimeout(std::chrono::seconds(30)), &completion, &QEventLoop::quit);
        completion.exec();
    }

    EXPECT_EQ(prompt.prompts, 3);
    EXPECT_TRUE(App::GetApplication().getDocuments().empty());
}

TEST_F(CloseAllDocumentsTest, cancelledSaveAsIsAskedAgainAfterAsynchronousSave)
{
    auto* unsaved = createSynchronousDocument("RetainCancelledSaveAs");
    ASSERT_NE(unsaved, nullptr);
    const std::string unsavedName = unsaved->getName();
    auto* saved = createDocument("RetainSavedAfterCancel");
    ASSERT_NE(saved, nullptr);
    ASSERT_NE(saved->executionLane(), nullptr);
    saveBaseline(saved);
    modifyDocument(saved);
    saved->purgeTouched();
    window->setActiveWindow(Gui::Application::Instance->getDocument(unsaved)->getActiveView());
    ASSERT_EQ(window->activeWindow()->getAppDocument(), unsaved);

    int fileDialogs = 0;
    QEventLoop completion;
    SavePromptHandler prompt(
        [&](int index, QMessageBox* box) {
            if (index <= 2) {
                clickPromptButton(box, QMessageBox::Save);
                return;
            }
            // The save of the other document has ended and resumed the close.
            clickPromptButton(box, QMessageBox::Cancel);
            completion.quit();
        },
        [&](QDialog* dialog) {
            if (qobject_cast<QFileDialog*>(dialog)) {
                ++fileDialogs;
            }
            else {
                ADD_FAILURE() << "Expected the Save As dialog";
            }
            dialog->reject();
        });
    const fastsignals::scoped_connection closed =
        App::GetApplication().signalDeletedDocument.connect([&] { completion.quit(); });

    runCloseAll();
    if (prompt.prompts < 3) {
        QTimer::singleShot(tests::scaledTimeout(std::chrono::seconds(30)), &completion, &QEventLoop::quit);
        completion.exec();
    }

    EXPECT_EQ(fileDialogs, 1);
    EXPECT_EQ(prompt.prompts, 3);
    EXPECT_EQ(App::GetApplication().getDocuments().size(), 2u);
    expectModified(unsavedName);
}

TEST_F(CloseAllDocumentsTest, failedSaveIsAskedAgainAfterOtherAsynchronousSave)
{
    auto* failing = createDocument("RetainFailedSave");
    ASSERT_NE(failing, nullptr);
    ASSERT_NE(failing->executionLane(), nullptr);
    const std::string failingName = failing->getName();
    const QString folder = directory.filePath("retain-failed");
    ASSERT_TRUE(QDir().mkpath(folder));
    const auto path = folder + QStringLiteral("/failing.FCStd");
    ASSERT_TRUE(failing->saveAsWithOutcome(path.toUtf8().constData(), false).succeeded());
    modifyDocument(failing);
    failing->purgeTouched();
    // A file in the place of the folder makes the save fail for every user.
    ASSERT_TRUE(QDir(folder).removeRecursively());
    QFile blocker(folder);
    ASSERT_TRUE(blocker.open(QIODevice::WriteOnly));
    ASSERT_EQ(blocker.write("block"), 5);
    blocker.close();
    auto* saved = createDocument("RetainSavedAfterFailure");
    ASSERT_NE(saved, nullptr);
    ASSERT_NE(saved->executionLane(), nullptr);
    saveBaseline(saved);
    modifyDocument(saved);
    saved->purgeTouched();
    window->setActiveWindow(Gui::Application::Instance->getDocument(failing)->getActiveView());
    ASSERT_EQ(window->activeWindow()->getAppDocument(), failing);

    int failureDialogs = 0;
    QEventLoop failure;
    QEventLoop completion;
    SavePromptHandler prompt(
        [&](int index, QMessageBox* box) {
            if (index == 1) {
                clickPromptButton(box, QMessageBox::Save);
                return;
            }
            if (index == 2) {
                if (failureDialogs == 0) {
                    QTimer::singleShot(tests::scaledTimeout(std::chrono::seconds(30)), &failure, &QEventLoop::quit);
                    failure.exec();
                }
                clickPromptButton(box, QMessageBox::Save);
                return;
            }
            clickPromptButton(box, QMessageBox::Cancel);
            completion.quit();
        },
        [&](QDialog* dialog) {
            auto* box = qobject_cast<QMessageBox*>(dialog);
            if (!box || box->standardButtons() != (QMessageBox::Discard | QMessageBox::Cancel)) {
                ADD_FAILURE() << "Expected the Save failed dialog";
                dialog->reject();
            }
            else {
                ++failureDialogs;
                clickPromptButton(box, QMessageBox::Cancel);
            }
            failure.quit();
        });
    const fastsignals::scoped_connection closed =
        App::GetApplication().signalDeletedDocument.connect([&] { completion.quit(); });

    runCloseAll();
    if (prompt.prompts < 3) {
        QTimer::singleShot(tests::scaledTimeout(std::chrono::seconds(30)), &completion, &QEventLoop::quit);
        completion.exec();
    }

    EXPECT_EQ(failureDialogs, 1);
    EXPECT_EQ(prompt.prompts, 3);
    EXPECT_EQ(App::GetApplication().getDocuments().size(), 2u);
    expectModified(failingName);
}

TEST_F(CloseAllDocumentsTest, closedSavedDocumentDoesNotBlockResumedDiscardDecision)
{
    auto* discarded = createSynchronousDocument("RetainClosedDiscarded");
    ASSERT_NE(discarded, nullptr);
    auto* savedThenClosed = createSynchronousDocument("RetainClosedFirstSaved");
    ASSERT_NE(savedThenClosed, nullptr);
    const std::string savedThenClosedName = savedThenClosed->getName();
    saveBaseline(savedThenClosed);
    modifyDocument(savedThenClosed);
    savedThenClosed->purgeTouched();
    auto* asyncSaved = createDocument("RetainClosedSecondAsync");
    ASSERT_NE(asyncSaved, nullptr);
    ASSERT_NE(asyncSaved->executionLane(), nullptr);
    saveBaseline(asyncSaved);
    modifyDocument(asyncSaved);
    asyncSaved->purgeTouched();
    window->setActiveWindow(Gui::Application::Instance->getDocument(discarded)->getActiveView());
    ASSERT_EQ(window->activeWindow()->getAppDocument(), discarded);

    SavePromptHandler prompt([&](int index, QMessageBox* box) {
        if (index == 1) {
            EXPECT_TRUE(box->text().contains(QString::fromStdString(discarded->getName())));
            clickPromptButton(box, QMessageBox::Discard);
            return;
        }
        if (index == 2) {
            EXPECT_TRUE(box->text().contains(QString::fromStdString(savedThenClosedName)));
            clickPromptButton(box, QMessageBox::Save);
            return;
        }
        if (index == 3) {
            EXPECT_TRUE(box->text().contains(QString::fromStdString(asyncSaved->getName())));
            clickPromptButton(box, QMessageBox::Save);
            return;
        }
        clickPromptButton(box, QMessageBox::Discard);
    });

    runCloseAll();

    // Close the already-saved document before the asynchronous save completes
    // and resumes Close All with the retained decisions.
    auto* asyncGui = Gui::Application::Instance->getDocument(asyncSaved);
    ASSERT_NE(asyncGui, nullptr);
    ASSERT_TRUE(asyncGui->isPendingLaneClose());
    ASSERT_TRUE(App::GetApplication().closeDocument(savedThenClosedName.c_str()));
    ASSERT_EQ(App::GetApplication().getDocument(savedThenClosedName.c_str()), nullptr);

    QEventLoop completion;
    const fastsignals::scoped_connection closed =
        App::GetApplication().signalDeletedDocument.connect([&] {
            if (App::GetApplication().getDocuments().empty()) {
                completion.quit();
            }
        });
    if (!App::GetApplication().getDocuments().empty()) {
        QTimer::singleShot(tests::scaledTimeout(std::chrono::seconds(30)), &completion, &QEventLoop::quit);
        completion.exec();
    }

    EXPECT_EQ(prompt.prompts, 3);
    EXPECT_TRUE(App::GetApplication().getDocuments().empty());
}

TEST_F(CloseAllDocumentsTest, saveAllTwoAsynchronousSavesKeepEarlierDiscardAcrossResumes)
{
    auto* discarded = createSynchronousDocument("RetainSaveAllDiscarded");
    ASSERT_NE(discarded, nullptr);
    auto* firstSaved = createDocument("RetainSaveAllFirst");
    ASSERT_NE(firstSaved, nullptr);
    auto* secondSaved = createDocument("RetainSaveAllSecond");
    ASSERT_NE(secondSaved, nullptr);
    for (auto* document : {firstSaved, secondSaved}) {
        ASSERT_NE(document->executionLane(), nullptr);
        saveBaseline(document);
        modifyDocument(document);
        document->purgeTouched();
    }
    window->setActiveWindow(Gui::Application::Instance->getDocument(discarded)->getActiveView());
    ASSERT_EQ(window->activeWindow()->getAppDocument(), discarded);

    // Discard the first document, then choose Save with "Apply to all" so both
    // asynchronous saves start without another prompt in between. The first
    // resume is guaranteed to see the second save still pending.
    SavePromptHandler prompt([&](int index, QMessageBox* box) {
        if (index == 1) {
            clickPromptButton(box, QMessageBox::Discard);
            return;
        }
        if (index == 2) {
            auto* applyToAll = box->findChild<QCheckBox*>();
            if (!applyToAll) {
                ADD_FAILURE() << "Save prompt has no apply-to-all checkbox";
                box->reject();
                return;
            }
            applyToAll->setChecked(true);
            clickPromptButton(box, QMessageBox::Save);
            return;
        }
        clickPromptButton(box, QMessageBox::Discard);
    });

    runCloseAll();

    auto* firstGui = Gui::Application::Instance->getDocument(firstSaved);
    auto* secondGui = Gui::Application::Instance->getDocument(secondSaved);
    ASSERT_NE(firstGui, nullptr);
    ASSERT_NE(secondGui, nullptr);
    ASSERT_TRUE(firstGui->isPendingLaneClose());
    ASSERT_TRUE(secondGui->isPendingLaneClose());

    QEventLoop completion;
    const fastsignals::scoped_connection closed =
        App::GetApplication().signalDeletedDocument.connect([&] {
            if (App::GetApplication().getDocuments().empty()) {
                completion.quit();
            }
        });
    if (!App::GetApplication().getDocuments().empty()) {
        QTimer::singleShot(tests::scaledTimeout(std::chrono::seconds(30)), &completion, &QEventLoop::quit);
        completion.exec();
    }

    EXPECT_EQ(prompt.prompts, 2);
    EXPECT_TRUE(App::GetApplication().getDocuments().empty());
}

TEST_F(CloseAllDocumentsTest, closeDuringSaveAsDialogAbortsWithoutUsingClosedDocument)
{
    auto* document = createSynchronousDocument("RepreflightSaveAsClosed");
    ASSERT_NE(document, nullptr);
    const std::string name = document->getName();
    const QString path = directory.filePath("repreflight-save-as-closed.FCStd");
    int fileDialogs = 0;
    SaveErrorCapture errorLog;
    SavePromptHandler prompt(
        [](int index, QMessageBox* box) {
            EXPECT_EQ(index, 1);
            box->button(QMessageBox::Save)->click();
        },
        [&](QDialog* dialog) {
            auto* file = qobject_cast<QFileDialog*>(dialog);
            if (!file) {
                ADD_FAILURE() << "Expected Save As";
                dialog->reject();
                return;
            }
            ++fileDialogs;
            EXPECT_TRUE(App::GetApplication().closeDocument(name.c_str()));
            file->selectFile(path);
            dialog->accept();
        }
    );

    runCloseAll();

    EXPECT_EQ(prompt.prompts, 1);
    EXPECT_EQ(fileDialogs, 1);
    EXPECT_TRUE(errorLog.hasUnavailableReport(name)) << errorLog.errors;
    EXPECT_EQ(App::GetApplication().getDocument(name.c_str()), nullptr);
    EXPECT_FALSE(QFileInfo::exists(path));
}

TEST_F(CloseAllDocumentsTest, replacementDuringSaveAsDialogGetsOwnPrompt)
{
    auto* original = createSynchronousDocument("RepreflightSaveAsReplaced");
    ASSERT_NE(original, nullptr);
    const std::string name = original->getName();
    const QString path = directory.filePath("repreflight-save-as-replaced.FCStd");
    App::Document* replacement = nullptr;
    std::string replacementName;
    int fileDialogs = 0;
    SaveErrorCapture errorLog;
    SavePromptHandler prompt(
        [&](int index, QMessageBox* box) {
            if (index == 1) {
                box->button(QMessageBox::Save)->click();
                return;
            }
            EXPECT_EQ(index, 2);
            EXPECT_TRUE(box->text().contains(QString::fromStdString(name)));
            auto* live = App::GetApplication().getDocument(name.c_str());
            ASSERT_NE(live, nullptr);
            EXPECT_EQ(live, replacement);
            EXPECT_TRUE(Gui::Application::Instance->getDocument(live)->isModified());
            clickPromptButton(box, QMessageBox::Discard);
        },
        [&](QDialog* dialog) {
            auto* file = qobject_cast<QFileDialog*>(dialog);
            if (!file) {
                ADD_FAILURE() << "Expected Save As";
                dialog->reject();
                return;
            }
            ++fileDialogs;
            EXPECT_TRUE(App::GetApplication().closeDocument(name.c_str()));
            replacement = createDocument(name.c_str());
            if (replacement) {
                replacementName = replacement->getName();
                modifyDocument(replacement);
            }
            file->selectFile(path);
            dialog->accept();
        }
    );

    runCloseAll();

    EXPECT_EQ(prompt.prompts, 2);
    EXPECT_EQ(fileDialogs, 1);
    ASSERT_NE(replacement, nullptr);
    EXPECT_EQ(replacementName, name);
    EXPECT_TRUE(errorLog.hasUnavailableReport(name)) << errorLog.errors;
    EXPECT_FALSE(QFileInfo::exists(path));
    EXPECT_TRUE(App::GetApplication().getDocuments().empty());
}

TEST_F(CloseAllDocumentsTest, closeDuringCancelledSaveAsDialogDoesNotTreatClosedDocumentAsFailedSave)
{
    auto* document = createSynchronousDocument("RepreflightSaveAsClosedCancel");
    ASSERT_NE(document, nullptr);
    const std::string name = document->getName();
    int fileDialogs = 0;
    SavePromptHandler prompt(
        [](int index, QMessageBox* box) {
            EXPECT_EQ(index, 1);
            box->button(QMessageBox::Save)->click();
        },
        [&](QDialog* dialog) {
            auto* file = qobject_cast<QFileDialog*>(dialog);
            if (!file) {
                ADD_FAILURE() << "Unexpected dialog after closed document cancelled Save As: "
                              << dialog->windowTitle().toStdString();
                dialog->reject();
                return;
            }
            ++fileDialogs;
            EXPECT_TRUE(App::GetApplication().closeDocument(name.c_str()));
            dialog->reject();
        }
    );

    runCloseAll();

    EXPECT_EQ(prompt.prompts, 1);
    EXPECT_EQ(fileDialogs, 1);
    EXPECT_EQ(App::GetApplication().getDocument(name.c_str()), nullptr);
    EXPECT_TRUE(App::GetApplication().getDocuments().empty());
}

TEST_F(CloseAllDocumentsTest, editDuringCancelledSaveAsDialogRepromptsWithoutSpuriousFailedSave)
{
    auto* document = createSynchronousDocument("RepreflightSaveAsEditedCancel");
    ASSERT_NE(document, nullptr);
    const std::string name = document->getName();
    int fileDialogs = 0;
    SavePromptHandler prompt(
        [&](int index, QMessageBox* box) {
            if (index == 1) {
                box->button(QMessageBox::Save)->click();
                return;
            }
            EXPECT_EQ(index, 2);
            EXPECT_TRUE(box->text().contains(QString::fromStdString(name)));
            clickPromptButton(box, QMessageBox::Discard);
        },
        [&](QDialog* dialog) {
            auto* file = qobject_cast<QFileDialog*>(dialog);
            if (!file) {
                ADD_FAILURE() << "Unexpected dialog after edited document cancelled Save As: "
                              << dialog->windowTitle().toStdString();
                dialog->reject();
                return;
            }
            ++fileDialogs;
            modifyDocument(document, "EditedDuringSaveAs");
            document->purgeTouched();
            dialog->reject();
        }
    );

    runCloseAll();

    EXPECT_EQ(prompt.prompts, 2);
    EXPECT_EQ(fileDialogs, 1);
    EXPECT_TRUE(App::GetApplication().getDocuments().empty());
}

TEST_F(CloseAllDocumentsTest, saveAsRejectsSealedDocumentBeforeDialog)
{
    auto* document = createSynchronousDocument("RepreflightSaveAsSealed");
    ASSERT_NE(document, nullptr);
    const std::string name = document->getName();
    auto* gui = Gui::Application::Instance->getDocument(document);
    ASSERT_NE(gui, nullptr);
    auto gate = App::propertyLinkLifetimeGate(document->collaborationService()).lock();
    ASSERT_TRUE(gate);
    const auto unseal = qScopeGuard([gate] { setGateSealed(gate, false); });
    setGateSealed(gate, true);

    int dialogs = 0;
    SavePromptHandler prompt(
        [](int, QMessageBox* box) {
            ADD_FAILURE() << "Unexpected save prompt";
            box->reject();
        },
        [&](QDialog* dialog) {
            ++dialogs;
            dialog->reject();
        }
    );
    SaveErrorCapture errorLog;

    EXPECT_FALSE(gui->saveAs());
    EXPECT_EQ(dialogs, 0);
    EXPECT_TRUE(errorLog.hasUnavailableReport(name)) << errorLog.errors;
    EXPECT_EQ(Gui::Application::Instance->getDocument(document), gui);
}

TEST_F(CloseAllDocumentsTest, closeAllSealedDocumentAbortsBeforeSaveDialog)
{
    auto* document = createSynchronousDocument("RepreflightCloseAllSealed");
    ASSERT_NE(document, nullptr);
    const std::string name = document->getName();
    auto gate = App::propertyLinkLifetimeGate(document->collaborationService()).lock();
    ASSERT_TRUE(gate);
    const auto unseal = qScopeGuard([gate] { setGateSealed(gate, false); });
    setGateSealed(gate, true);

    int fileDialogs = 0;
    SavePromptHandler prompt(
        [](int index, QMessageBox* box) {
            EXPECT_EQ(index, 1);
            box->button(QMessageBox::Save)->click();
        },
        [&](QDialog* dialog) {
            ++fileDialogs;
            dialog->reject();
        }
    );

    runCloseAll();

    EXPECT_EQ(prompt.prompts, 1);
    EXPECT_EQ(fileDialogs, 0);
    auto* live = App::GetApplication().getDocument(name.c_str());
    ASSERT_NE(live, nullptr);
    EXPECT_TRUE(Gui::Application::Instance->getDocument(live)->isModified());
}

}  // namespace

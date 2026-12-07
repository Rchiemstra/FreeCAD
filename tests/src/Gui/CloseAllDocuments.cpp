// SPDX-License-Identifier: LGPL-2.1-or-later

#include <gtest/gtest.h>

#include <functional>
#include <string>
#include <utility>
#include <vector>

#include <QAbstractButton>
#include <QApplication>
#include <QCheckBox>
#include <QCloseEvent>
#include <QDialog>
#include <QEvent>
#include <QFileDialog>
#include <QMessageBox>
#include <QScopeGuard>
#include <QTemporaryDir>
#include <QTimer>

#include <App/Application.h>
#include <App/CollaborationRegistry.h>
#include <App/Document.h>
#include <App/DocumentObject.h>
#include <Base/Exception.h>
#include <Gui/Application.h>
#include <Gui/Command.h>
#include <Gui/Document.h>
#include <Gui/DocumentSetSnapshot.h>
#include <Gui/MainWindow.h>
#include <Gui/MDIView.h>
#include <src/App/InitApplication.h>

namespace
{

// Run once inside each real save dialog's nested event loop, after it is shown.
class SavePromptHandler: public QObject
{
public:
    explicit SavePromptHandler(
        std::function<void(QMessageBox*)> action,
        std::function<void(QDialog*)> otherDialog = {}
    )
        : action(std::move(action))
        , otherDialog(std::move(otherDialog))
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
                    action(box);
                }
                else if (otherDialog) {
                    otherDialog(dialog);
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
    std::function<void(QMessageBox*)> action;
    std::function<void(QDialog*)> otherDialog;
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

    App::Document* createDocument(const char* prefix)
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
            if (gui) {
                // Use a real document window without requiring an OpenGL context.
                auto* view = new Gui::MDIView(gui, nullptr);
                window->addWindow(view);
                window->setActiveWindow(view);
                EXPECT_EQ(window->activeWindow(), view);
            }
        }
        return doc;
    }

    void modifyDocument(App::Document* doc)
    {
        ASSERT_NE(doc, nullptr);
        ASSERT_NE(doc->addObject("App::FeatureTest", "UnsavedFeature"), nullptr);
        auto* gui = Gui::Application::Instance->getDocument(doc);
        ASSERT_NE(gui, nullptr);
        ASSERT_TRUE(gui->isModified());
    }

    void runCloseAll()
    {
        auto& commands = Gui::Application::Instance->commandManager();
        auto* command = commands.getCommandByName("Std_CloseAllWindows");
        ASSERT_NE(command, nullptr);
        ASSERT_TRUE(command->isActive());
        commands.runCommandByName("Std_CloseAllWindows");
    }

    void expectModified(const std::string& name)
    {
        auto* doc = App::GetApplication().getDocument(name.c_str());
        ASSERT_NE(doc, nullptr) << name;
        auto* gui = Gui::Application::Instance->getDocument(doc);
        ASSERT_NE(gui, nullptr);
        EXPECT_TRUE(gui->isModified());
        EXPECT_NE(doc->getObject("UnsavedFeature"), nullptr);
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

    void failedSynchronousSave(bool editDuringSave, bool editDuringDecision)
    {
        auto* doc = createSynchronousDocument("CloseAllFailedSave");
        ASSERT_NE(doc, nullptr);
        const std::string name = doc->getName();
        saveBaseline(doc);
        doc->getObject("UnsavedFeature")->Label.setValue("edit before failed save");
        ASSERT_TRUE(doc->hasPendingFileChanges());
        ASSERT_FALSE(doc->lastCanonicalSaveFailed());
        fastsignals::scoped_connection failSerialization = doc->signalSaveDocument.connect(
            [](Base::Writer&) { throw Base::FileException("injected synchronous save failure"); }
        );

        int saveErrors = 0;
        int failedSaveDecisions = 0;
        SavePromptHandler prompt(
            [](QMessageBox* box) { box->button(QMessageBox::Save)->click(); },
            [&](QDialog* dialog) {
                auto* box = qobject_cast<QMessageBox*>(dialog);
                if (!box) {
                    ADD_FAILURE() << "Expected a synchronous save error";
                    dialog->reject();
                    return;
                }
                EXPECT_TRUE(doc->lastCanonicalSaveFailed());
                if (auto* no = box->button(QMessageBox::No)) {
                    ++saveErrors;
                    if (editDuringSave) {
                        doc->getObject("UnsavedFeature")->Label.setValue("edit during save error");
                    }
                    no->click();
                }
                else if (auto* discard = box->button(QMessageBox::Discard)) {
                    ++failedSaveDecisions;
                    if (editDuringDecision) {
                        doc->getObject("UnsavedFeature")
                            ->Label.setValue("edit during failed-save decision");
                    }
                    discard->click();
                }
                else {
                    ADD_FAILURE() << "Unexpected save error dialog";
                    dialog->reject();
                }
            }
        );
        runCloseAll();
        EXPECT_EQ(prompt.prompts, 1);
        EXPECT_EQ(saveErrors, 1);
        EXPECT_EQ(failedSaveDecisions, 1);
        if (editDuringSave || editDuringDecision) {
            expectModified(name);
        }
        else {
            EXPECT_TRUE(App::GetApplication().getDocuments().empty());
        }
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

TEST_F(CloseAllDocumentsTest, abortsForModifiedDocumentCreatedDuringSavePrompt)
{
    auto* original = createDocument("CloseAllOriginal");
    ASSERT_NE(original, nullptr);
    const std::string originalName = original->getName();
    modifyDocument(original);

    std::string createdName;
    {
        SavePromptHandler prompt([&](QMessageBox* box) {
            EXPECT_TRUE(box->text().contains(QString::fromStdString(originalName)));
            auto* created = createDocument("CloseAllCreated");
            if (created) {
                createdName = created->getName();
                modifyDocument(created);
            }
            box->button(QMessageBox::Discard)->click();
        });
        runCloseAll();
        EXPECT_EQ(prompt.prompts, 1);
    }

    ASSERT_FALSE(createdName.empty());
    expectModified(originalName);
    expectModified(createdName);
    ASSERT_EQ(App::GetApplication().getDocuments().size(), 2u);

    // A fresh attempt must give the new document its own save decision.
    SavePromptHandler cancel([&](QMessageBox* box) {
        EXPECT_TRUE(box->text().contains(QString::fromStdString(createdName)));
        box->button(QMessageBox::Cancel)->click();
    });
    runCloseAll();
    EXPECT_EQ(cancel.prompts, 1);
    expectModified(createdName);
    expectModified(originalName);
}

TEST_F(CloseAllDocumentsTest, discardAllDoesNotAuthorizeDocumentCreatedDuringPrompt)
{
    modifyDocument(createDocument("CloseAllFirst"));
    modifyDocument(createDocument("CloseAllSecond"));

    SavePromptHandler prompt([&](QMessageBox* box) {
        auto* applyToAll = box->findChild<QCheckBox*>();
        EXPECT_NE(applyToAll, nullptr);
        if (applyToAll) {
            applyToAll->setChecked(true);
        }
        modifyDocument(createDocument("CloseAllCreated"));
        box->button(QMessageBox::Discard)->click();
    });
    runCloseAll();

    EXPECT_EQ(prompt.prompts, 1);
    ASSERT_EQ(names.size(), 3u);
    EXPECT_EQ(App::GetApplication().getDocuments().size(), 3u);
    for (const auto& name : names) {
        expectModified(name);
    }
}

TEST_F(CloseAllDocumentsTest, quitPreflightRejectsDocumentCreatedDuringSavePrompt)
{
    modifyDocument(createDocument("CloseAllOriginal"));
    SavePromptHandler prompt([&](QMessageBox* box) {
        modifyDocument(createDocument("CloseAllCreated"));
        box->button(QMessageBox::Discard)->click();
    });

    QCloseEvent event;
    Gui::Application::Instance->tryClose(&event);

    EXPECT_FALSE(event.isAccepted());
    EXPECT_EQ(prompt.prompts, 1);
    EXPECT_EQ(App::GetApplication().getDocuments().size(), 2u);
    for (const auto& name : names) {
        expectModified(name);
    }
}

TEST_F(CloseAllDocumentsTest, abortsForDocumentCreatedDuringFailedSaveDecision)
{
    modifyDocument(createDocument("CloseAllOriginal"));
    bool cancelledSaveAs = false;
    int failedSaveDecisions = 0;
    SavePromptHandler prompt(
        [](QMessageBox* box) { box->button(QMessageBox::Save)->click(); },
        [&](QDialog* dialog) {
            if (qobject_cast<QFileDialog*>(dialog)) {
                cancelledSaveAs = true;
                dialog->reject();
                return;
            }
            auto* box = qobject_cast<QMessageBox*>(dialog);
            if (!box || box->standardButtons() != (QMessageBox::Discard | QMessageBox::Cancel)) {
                ADD_FAILURE() << "Expected the aggregate failed-save decision";
                dialog->reject();
                return;
            }
            ++failedSaveDecisions;
            modifyDocument(createDocument("CloseAllFailedSaveCreated"));
            box->button(QMessageBox::Discard)->click();
        }
    );

    runCloseAll();

    EXPECT_EQ(prompt.prompts, 1);
    EXPECT_TRUE(cancelledSaveAs);
    EXPECT_EQ(failedSaveDecisions, 1);
    EXPECT_EQ(App::GetApplication().getDocuments().size(), 2u);
    for (const auto& name : names) {
        expectModified(name);
    }
}

TEST_F(CloseAllDocumentsTest, abortsWhenEarlierCleanDocumentIsModifiedDuringPrompt)
{
    auto* clean = createDocument("CloseAllClean");
    ASSERT_NE(clean, nullptr);
    auto* cleanGui = Gui::Application::Instance->getDocument(clean);
    cleanGui->setModified(false);
    ASSERT_FALSE(cleanGui->isModified());
    modifyDocument(createDocument("CloseAllModified"));
    window->setActiveWindow(cleanGui->getActiveView());
    ASSERT_EQ(window->activeWindow()->getAppDocument(), clean);
    SavePromptHandler prompt([&](QMessageBox* box) {
        modifyDocument(clean);
        box->button(QMessageBox::Discard)->click();
    });

    runCloseAll();

    EXPECT_EQ(prompt.prompts, 1);
    EXPECT_EQ(App::GetApplication().getDocuments().size(), 2u);
    for (const auto& name : names) {
        expectModified(name);
    }
}

TEST_F(CloseAllDocumentsTest, abortsWhenDiscardedDocumentIsEditedDuringLaterPrompt)
{
    auto* first = createDocument("CloseAllFirst");
    ASSERT_NE(first, nullptr);
    modifyDocument(first);
    modifyDocument(createDocument("CloseAllSecond"));
    window->setActiveWindow(Gui::Application::Instance->getDocument(first)->getActiveView());
    ASSERT_EQ(window->activeWindow()->getAppDocument(), first);
    int decisions = 0;
    SavePromptHandler prompt([&](QMessageBox* box) {
        if (++decisions == 2) {
            EXPECT_NE(first->addObject("App::FeatureTest", "LaterEdit"), nullptr);
        }
        box->button(QMessageBox::Discard)->click();
    });

    runCloseAll();

    EXPECT_EQ(prompt.prompts, 2);
    ASSERT_EQ(App::GetApplication().getDocuments().size(), 2u);
    for (const auto& name : names) {
        expectModified(name);
    }
    EXPECT_NE(first->getObject("LaterEdit"), nullptr);
}

TEST_F(CloseAllDocumentsTest, abortsForDocumentReplacedDuringSavePrompt)
{
    auto* original = createDocument("CloseAllReplaced");
    ASSERT_NE(original, nullptr);
    const std::string name = original->getName();
    modifyDocument(original);
    SavePromptHandler prompt([&](QMessageBox* box) {
        EXPECT_TRUE(App::GetApplication().closeDocument(name.c_str()));
        auto* replacement = createDocument(name.c_str());
        if (replacement) {
            EXPECT_EQ(replacement->getName(), name);
            modifyDocument(replacement);
        }
        box->button(QMessageBox::Discard)->click();
    });

    runCloseAll();

    EXPECT_EQ(prompt.prompts, 1);
    EXPECT_EQ(App::GetApplication().getDocuments().size(), 1u);
    expectModified(name);
}

class ModalWarningHandler: public QObject
{
public:
    ModalWarningHandler()
    {
        qApp->installEventFilter(this);
    }

    ~ModalWarningHandler() override
    {
        qApp->removeEventFilter(this);
    }

protected:
    bool eventFilter(QObject* watched, QEvent* event) override
    {
        auto* dialog = qobject_cast<QDialog*>(watched);
        if (event->type() == QEvent::Show && dialog && dialog->isModal()) {
            QTimer::singleShot(0, dialog, [dialog] { dialog->accept(); });
        }
        return QObject::eventFilter(watched, event);
    }
};

class PassiveCloseCallback: public Gui::MDIView
{
public:
    explicit PassiveCloseCallback(std::function<void()> callback, bool accepted = true)
        : Gui::MDIView(nullptr, nullptr)
        , callback(std::move(callback))
        , accepted(accepted)
    {}

    bool canClose() override
    {
        if (callback) {
            std::exchange(callback, {})();
        }
        return accepted;
    }

private:
    std::function<void()> callback;
    bool accepted;
};

TEST_F(CloseAllDocumentsTest, quitRejectsDocumentCreatedByPassiveView)
{
    auto* original = createDocument("CloseAllOriginal");
    ASSERT_NE(original, nullptr);
    Gui::Application::Instance->getDocument(original)->setModified(false);
    ASSERT_FALSE(Gui::Application::Instance->getDocument(original)->isModified());
    bool callbackRan = false;
    PassiveCloseCallback passive([&] {
        callbackRan = true;
        modifyDocument(createDocument("CloseAllPassiveCreated"));
    });

    QCloseEvent event;
    Gui::Application::Instance->tryClose(&event);

    EXPECT_TRUE(callbackRan);
    EXPECT_FALSE(event.isAccepted());
    EXPECT_EQ(App::GetApplication().getDocuments().size(), 2u);
    ASSERT_EQ(names.size(), 2u);
    EXPECT_NE(App::GetApplication().getDocument(names.front().c_str()), nullptr);
    expectModified(names.back());
}

TEST_F(CloseAllDocumentsTest, quitRejectsPassiveViewThatDetachesDuringCanClose)
{
    auto* doc = createDocument("CloseAllPassiveDetach");
    ASSERT_NE(doc, nullptr);
    Gui::Application::Instance->getDocument(doc)->setModified(false);
    PassiveCloseCallback passive([&] {
        Gui::Application::Instance->detachView(&passive);
    });
    // A duplicate attachment leaves a second snapshot entry for the view that
    // detaches itself; the preflight must reject it instead of using it again.
    Gui::Application::Instance->attachView(&passive);

    QCloseEvent event;
    Gui::Application::Instance->tryClose(&event);

    EXPECT_FALSE(event.isAccepted());
    EXPECT_NE(App::GetApplication().getDocument(names.front().c_str()), nullptr);
}

TEST_F(CloseAllDocumentsTest, quitRejectsPassiveViewEditDuringCanClose)
{
    auto* doc = createDocument("CloseAllPassiveEdit");
    ASSERT_NE(doc, nullptr);
    const std::string name = doc->getName();
    Gui::Application::Instance->getDocument(doc)->setModified(false);
    bool callbackRan = false;
    PassiveCloseCallback passive([&] {
        callbackRan = true;
        modifyDocument(doc);
    });

    QCloseEvent event;
    Gui::Application::Instance->tryClose(&event);

    EXPECT_TRUE(callbackRan);
    EXPECT_FALSE(event.isAccepted());
    expectModified(name);
}

TEST_F(CloseAllDocumentsTest, quitRejectsPassiveViewCancellation)
{
    auto* doc = createDocument("CloseAllPassiveCancel");
    ASSERT_NE(doc, nullptr);
    Gui::Application::Instance->getDocument(doc)->setModified(false);
    PassiveCloseCallback passive({}, false);

    QCloseEvent event;
    Gui::Application::Instance->tryClose(&event);

    EXPECT_FALSE(event.isAccepted());
    EXPECT_NE(App::GetApplication().getDocument(names.front().c_str()), nullptr);
}

TEST_F(CloseAllDocumentsTest, quitClosesWithMultipleStablePassiveViews)
{
    auto* doc = createDocument("CloseAllPassiveStable");
    ASSERT_NE(doc, nullptr);
    Gui::Application::Instance->getDocument(doc)->setModified(false);
    bool firstRan = false;
    bool secondRan = false;
    PassiveCloseCallback first([&] { firstRan = true; });
    PassiveCloseCallback second([&] { secondRan = true; });

    QCloseEvent event;
    Gui::Application::Instance->tryClose(&event);

    EXPECT_TRUE(firstRan);
    EXPECT_TRUE(secondRan);
    EXPECT_TRUE(event.isAccepted());
    EXPECT_TRUE(App::GetApplication().getDocuments().empty());
    names.clear();
}

TEST_F(CloseAllDocumentsTest, messageDispatchWithoutActiveView)
{
    auto* doc = createDocument("CloseAllMessageDispatch");
    ASSERT_NE(doc, nullptr);

    (void)Gui::Application::Instance->sendMsgToActiveView("ViewFit");
    (void)Gui::Application::Instance->sendHasMsgToActiveView("ViewFit");
    (void)Gui::Application::Instance->sendMsgToFocusView("ViewFit");
    (void)Gui::Application::Instance->sendHasMsgToFocusView("ViewFit");
}

TEST_F(CloseAllDocumentsTest, closeAllDocumentsRejectsNonClosableDocument)
{
    auto* doc = createDocument("CloseAllNonClosable");
    ASSERT_NE(doc, nullptr);
    Gui::Application::Instance->getDocument(doc)->setModified(false);
    doc->setClosable(false);
    const auto restore = qScopeGuard([&] { doc->setClosable(true); });
    ModalWarningHandler warning;

    EXPECT_FALSE(window->closeAllDocuments(false));
    EXPECT_NE(App::GetApplication().getDocument(names.front().c_str()), nullptr);
}

TEST_F(CloseAllDocumentsTest, closesStableDocumentSetAfterDiscard)
{
    modifyDocument(createDocument("CloseAllStable"));
    SavePromptHandler prompt([](QMessageBox* box) { box->button(QMessageBox::Discard)->click(); });

    runCloseAll();

    EXPECT_EQ(prompt.prompts, 1);
    EXPECT_TRUE(App::GetApplication().getDocuments().empty());
}

TEST_F(CloseAllDocumentsTest, discardAllRejectsLaterCleanDocumentEditedDuringPrompt)
{
    auto* first = createDocument("CloseAllPrompted");
    ASSERT_NE(first, nullptr);
    modifyDocument(first);
    auto* later = createDocument("CloseAllLaterClean");
    ASSERT_NE(later, nullptr);
    auto* laterGui = Gui::Application::Instance->getDocument(later);
    laterGui->setModified(false);
    ASSERT_FALSE(laterGui->isModified());
    window->setActiveWindow(Gui::Application::Instance->getDocument(first)->getActiveView());
    ASSERT_EQ(window->activeWindow()->getAppDocument(), first);
    SavePromptHandler prompt([&](QMessageBox* box) {
        auto* applyToAll = box->findChild<QCheckBox*>();
        ASSERT_NE(applyToAll, nullptr);
        applyToAll->setChecked(true);
        modifyDocument(later);
        box->button(QMessageBox::Discard)->click();
    });

    runCloseAll();

    EXPECT_EQ(prompt.prompts, 1);
    EXPECT_EQ(App::GetApplication().getDocuments().size(), 2u);
    for (const auto& name : names) {
        expectModified(name);
    }
}

TEST_F(CloseAllDocumentsTest, discardRejectsDocumentEditedDuringItsOwnPrompt)
{
    auto* doc = createDocument("CloseAllOwnPrompt");
    ASSERT_NE(doc, nullptr);
    const std::string name = doc->getName();
    modifyDocument(doc);
    SavePromptHandler prompt([&](QMessageBox* box) {
        doc->getObject("UnsavedFeature")->Label.setValue("edit during own prompt");
        box->button(QMessageBox::Discard)->click();
    });

    runCloseAll();

    EXPECT_EQ(prompt.prompts, 1);
    expectModified(name);
}

TEST_F(CloseAllDocumentsTest, rejectsEditToDocumentSkippedAfterEarlierPrompt)
{
    auto* first = createDocument("CloseAllPrompted");
    ASSERT_NE(first, nullptr);
    modifyDocument(first);
    auto* skipped = createDocument("CloseAllSkipped");
    ASSERT_NE(skipped, nullptr);
    modifyDocument(skipped);
    Gui::Application::Instance->getDocument(skipped)->markSkipSaveOnClose();
    window->setActiveWindow(Gui::Application::Instance->getDocument(first)->getActiveView());
    ASSERT_EQ(window->activeWindow()->getAppDocument(), first);
    SavePromptHandler prompt([&](QMessageBox* box) {
        skipped->getObject("UnsavedFeature")->Label.setValue("edit after earlier skip decision");
        box->button(QMessageBox::Discard)->click();
    });

    runCloseAll();

    EXPECT_EQ(prompt.prompts, 1);
    EXPECT_EQ(App::GetApplication().getDocuments().size(), 2u);
    for (const auto& name : names) {
        expectModified(name);
    }
}

TEST_F(CloseAllDocumentsTest, rejectsEditAfterSynchronousSaveWrites)
{
    auto* doc = createSynchronousDocument("CloseAllSyncSave");
    ASSERT_NE(doc, nullptr);
    const std::string name = doc->getName();
    saveBaseline(doc);
    doc->getObject("UnsavedFeature")->Label.setValue("edit before close");
    int saved = 0;
    fastsignals::scoped_connection observer = doc->signalFinishSave.connect([&](const App::Document&,
                                                                                const std::string&) {
        ++saved;
        doc->getObject("UnsavedFeature")->Label.setValue("edit after canonical write");
    });
    SavePromptHandler prompt([](QMessageBox* box) { box->button(QMessageBox::Save)->click(); });

    runCloseAll();

    EXPECT_EQ(prompt.prompts, 1);
    EXPECT_EQ(saved, 1);
    expectModified(name);
}

TEST_F(CloseAllDocumentsTest, rejectsEditAfterSynchronousSaveAsWrites)
{
    auto* doc = createSynchronousDocument("CloseAllSyncSaveAs");
    ASSERT_NE(doc, nullptr);
    const std::string name = doc->getName();
    const auto path = directory.filePath("save-as.FCStd");
    int saved = 0;
    int saveAsDecisions = 0;
    fastsignals::scoped_connection observer = doc->signalFinishSave.connect([&](const App::Document&,
                                                                                const std::string&) {
        ++saved;
        doc->getObject("UnsavedFeature")->Label.setValue("edit after Save As write");
    });
    SavePromptHandler prompt(
        [](QMessageBox* box) { box->button(QMessageBox::Save)->click(); },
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
    EXPECT_EQ(saved, 1);
    expectModified(name);
}

TEST_F(CloseAllDocumentsTest, closesAfterCleanSynchronousSave)
{
    auto* doc = createSynchronousDocument("CloseAllCleanSave");
    ASSERT_NE(doc, nullptr);
    saveBaseline(doc);
    doc->getObject("UnsavedFeature")->Label.setValue("edit saved by close");
    SavePromptHandler prompt([&](QMessageBox* box) {
        doc->getObject("UnsavedFeature")->Label.setValue("latest edit covered by Save");
        box->button(QMessageBox::Save)->click();
    });

    runCloseAll();

    EXPECT_EQ(prompt.prompts, 1);
    EXPECT_TRUE(App::GetApplication().getDocuments().empty());
}

TEST_F(CloseAllDocumentsTest, closesAfterCleanSynchronousSaveAs)
{
    auto* doc = createSynchronousDocument("CloseAllCleanSaveAs");
    ASSERT_NE(doc, nullptr);
    const auto path = directory.filePath("clean-save-as.FCStd");
    int saveAsDecisions = 0;
    SavePromptHandler prompt(
        [](QMessageBox* box) { box->button(QMessageBox::Save)->click(); },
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

TEST_F(CloseAllDocumentsTest, rejectsDocumentCreatedDuringSynchronousSaveAs)
{
    auto* doc = createSynchronousDocument("CloseAllSaveAsCreated");
    ASSERT_NE(doc, nullptr);
    const auto path = directory.filePath("save-as-created.FCStd");
    bool created = false;
    fastsignals::scoped_connection observer =
        doc->signalFinishSave.connect([&](const App::Document&, const std::string&) {
            if (!created) {
                created = true;
                createDocument("CloseAllCreatedDuringSaveAs");
            }
        });
    SavePromptHandler prompt(
        [](QMessageBox* box) { box->button(QMessageBox::Save)->click(); },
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

    EXPECT_EQ(prompt.prompts, 1);
    EXPECT_TRUE(created);
    EXPECT_EQ(App::GetApplication().getDocuments().size(), 2u);
}

TEST_F(CloseAllDocumentsTest, rejectsDocumentCreatedDuringSynchronousSave)
{
    auto* doc = createSynchronousDocument("CloseAllSaveCreated");
    ASSERT_NE(doc, nullptr);
    saveBaseline(doc);
    doc->getObject("UnsavedFeature")->Label.setValue("edit before close");
    bool created = false;
    fastsignals::scoped_connection observer =
        doc->signalFinishSave.connect([&](const App::Document&, const std::string&) {
            if (!created) {
                created = true;
                createDocument("CloseAllCreatedDuringSave");
            }
        });
    SavePromptHandler prompt([](QMessageBox* box) { box->button(QMessageBox::Save)->click(); });

    runCloseAll();

    EXPECT_EQ(prompt.prompts, 1);
    EXPECT_TRUE(created);
    EXPECT_EQ(App::GetApplication().getDocuments().size(), 2u);
}

TEST_F(CloseAllDocumentsTest, rejectsDocumentCreatedDuringFailedSaveOverlay)
{
    auto* doc = createSynchronousDocument("CloseAllFailedOverlay");
    ASSERT_NE(doc, nullptr);
    saveBaseline(doc);
    doc->getObject("UnsavedFeature")->Label.setValue("edit before failed save");
    fastsignals::scoped_connection failSerialization = doc->signalSaveDocument.connect(
        [](Base::Writer&) { throw Base::FileException("injected synchronous save failure"); }
    );
    bool created = false;
    SavePromptHandler prompt(
        [](QMessageBox* box) { box->button(QMessageBox::Save)->click(); },
        [&](QDialog* dialog) {
            auto* box = qobject_cast<QMessageBox*>(dialog);
            if (!box) {
                ADD_FAILURE() << "Expected a save dialog";
                dialog->reject();
                return;
            }
            if (auto* no = box->button(QMessageBox::No)) {
                no->click();
                return;
            }
            if (auto* discard = box->button(QMessageBox::Discard)) {
                if (!created) {
                    created = true;
                    createDocument("CloseAllCreatedDuringFailedOverlay");
                }
                discard->click();
                return;
            }
            dialog->reject();
        }
    );

    runCloseAll();

    EXPECT_EQ(prompt.prompts, 1);
    EXPECT_TRUE(created);
    EXPECT_EQ(App::GetApplication().getDocuments().size(), 2u);
}

TEST_F(CloseAllDocumentsTest, permitsDiscardAfterFailureOverlayWithoutContentEdit)
{
    failedSynchronousSave(false, false);
}

TEST_F(CloseAllDocumentsTest, rejectsContentEditDuringSynchronousSaveFailure)
{
    failedSynchronousSave(true, false);
}

TEST_F(CloseAllDocumentsTest, rejectsContentEditDuringFailedSaveDecision)
{
    failedSynchronousSave(false, true);
}

TEST_F(CloseAllDocumentsTest, closeAllDocumentsAcceptsEmptyDocumentSet)
{
    ASSERT_TRUE(App::GetApplication().getDocuments().empty());
    EXPECT_TRUE(window->closeAllDocuments(false));
    EXPECT_TRUE(App::GetApplication().getDocuments().empty());
}

TEST_F(CloseAllDocumentsTest, snapshotRejectsDocumentWhoseIdentityDisappearsDuringClose)
{
    auto* doc = createDocument("CloseAllSnapshotLostIdentity");
    ASSERT_NE(doc, nullptr);
    const std::string name = doc->getName();
    Gui::DocumentSetSnapshot beforeClose;
    ASSERT_TRUE(beforeClose.matches());
    auto& registry = const_cast<App::CollaborationRegistry&>(
        App::GetApplication().collaborationRegistry()
    );

    bool notified = false;
    bool beforeCloseMatched = true;
    bool missingIdentityMatched = true;
    fastsignals::scoped_connection notification =
        App::GetApplication().signalDeleteDocument.connect([&](const App::Document& closing) {
            notified = true;
            EXPECT_TRUE(registry.closeDocument(closing).has_value());
            beforeCloseMatched = beforeClose.matches();
            Gui::DocumentSetSnapshot missingIdentity;
            missingIdentityMatched = missingIdentity.matches();
        });

    EXPECT_TRUE(App::GetApplication().closeDocument(name.c_str()));
    EXPECT_TRUE(notified);
    EXPECT_FALSE(beforeCloseMatched);
    EXPECT_FALSE(missingIdentityMatched);
}

TEST_F(CloseAllDocumentsTest, snapshotObservesClosingIdentityDuringDeleteNotification)
{
    auto* doc = createDocument("CloseAllSnapshotDeleteSignal");
    ASSERT_NE(doc, nullptr);
    const std::string name = doc->getName();
    Gui::DocumentSetSnapshot beforeClose;
    ASSERT_TRUE(beforeClose.matches());

    bool notified = false;
    bool beforeCloseMatched = true;
    bool closingSnapshotMatched = true;
    fastsignals::scoped_connection notification =
        App::GetApplication().signalDeleteDocument.connect([&](const App::Document&) {
            notified = true;
            beforeCloseMatched = beforeClose.matches();
            Gui::DocumentSetSnapshot closing;
            closingSnapshotMatched = closing.matches();
        });

    ASSERT_TRUE(App::GetApplication().closeDocument(name.c_str()));
    EXPECT_TRUE(notified);
    EXPECT_FALSE(beforeCloseMatched);
    EXPECT_FALSE(closingSnapshotMatched);
}

TEST_F(CloseAllDocumentsTest, snapshotWithSeveralDocumentsMatchesWhileStable)
{
    auto* first = createDocument("CloseAllSnapshotMultiFirst");
    auto* second = createDocument("CloseAllSnapshotMultiSecond");
    auto* third = createDocument("CloseAllSnapshotMultiThird");
    ASSERT_NE(first, nullptr);
    ASSERT_NE(second, nullptr);
    ASSERT_NE(third, nullptr);

    Gui::DocumentSetSnapshot snapshot;
    ASSERT_TRUE(snapshot.matches());
    Gui::DocumentSetSnapshot secondSnapshot;
    ASSERT_TRUE(secondSnapshot.matches());

    snapshot.beginSynchronousSave(second);
    snapshot.endSynchronousSave(second);
    snapshot.acceptChanges(second);
    EXPECT_TRUE(snapshot.matches());
    EXPECT_TRUE(secondSnapshot.matches());
}

TEST_F(CloseAllDocumentsTest, closesDocumentWithMultipleObjects)
{
    auto* doc = createDocument("CloseAllMultipleObjects");
    ASSERT_NE(doc, nullptr);
    ASSERT_NE(doc->addObject("App::FeatureTest", "FirstFeature"), nullptr);
    ASSERT_NE(doc->addObject("App::FeatureTest", "SecondFeature"), nullptr);
    ASSERT_NE(doc->addObject("App::FeatureTest", "ThirdFeature"), nullptr);
    ASSERT_TRUE(Gui::Application::Instance->getDocument(doc)->isModified());
    SavePromptHandler prompt([](QMessageBox* box) { box->button(QMessageBox::Discard)->click(); });

    runCloseAll();

    EXPECT_EQ(prompt.prompts, 1);
    EXPECT_TRUE(App::GetApplication().getDocuments().empty());
    names.clear();
}

TEST_F(CloseAllDocumentsTest, snapshotEmptyDocumentSetStaysAuthorizedOnlyWhileEmpty)
{
    ASSERT_TRUE(App::GetApplication().getDocuments().empty());
    Gui::DocumentSetSnapshot snapshot;
    EXPECT_TRUE(snapshot.matches());

    ASSERT_NE(createDocument("CloseAllSnapshotFirst"), nullptr);
    EXPECT_FALSE(snapshot.matches());
}

TEST_F(CloseAllDocumentsTest, snapshotRejectsRemovedDocumentWithUnchangedCount)
{
    auto* doc = createDocument("CloseAllSnapshotRemoved");
    ASSERT_NE(doc, nullptr);
    const std::string name = doc->getName();
    Gui::DocumentSetSnapshot snapshot;
    ASSERT_TRUE(snapshot.matches());

    ASSERT_TRUE(App::GetApplication().closeDocument(name.c_str()));
    ASSERT_NE(createDocument("CloseAllSnapshotReplacement"), nullptr);

    EXPECT_FALSE(snapshot.matches());
    EXPECT_FALSE(snapshot.hasUnapprovedChanges());
}

TEST_F(CloseAllDocumentsTest, snapshotRejectsRemovedDocumentAmongSeveral)
{
    auto* removed = createDocument("CloseAllSnapshotRemovedMulti");
    auto* kept = createDocument("CloseAllSnapshotKeptMulti");
    ASSERT_NE(removed, nullptr);
    ASSERT_NE(kept, nullptr);
    const std::string name = removed->getName();
    Gui::DocumentSetSnapshot snapshot;
    ASSERT_TRUE(snapshot.matches());

    ASSERT_TRUE(App::GetApplication().closeDocument(name.c_str()));
    ASSERT_NE(createDocument("CloseAllSnapshotReplacementMulti"), nullptr);

    EXPECT_FALSE(snapshot.matches());
    EXPECT_FALSE(snapshot.hasUnapprovedChanges());
}

TEST_F(CloseAllDocumentsTest, snapshotAcceptsStableSaveBookkeeping)
{
    auto* doc = createDocument("CloseAllSnapshotStable");
    ASSERT_NE(doc, nullptr);
    Gui::DocumentSetSnapshot snapshot;
    ASSERT_TRUE(snapshot.matches());
    EXPECT_FALSE(snapshot.hasUnapprovedChanges());

    snapshot.beginSynchronousSave(doc);
    snapshot.acceptChanges(doc);
    snapshot.endSynchronousSave(doc);

    EXPECT_TRUE(snapshot.matches());
    EXPECT_FALSE(snapshot.hasUnapprovedChanges());
}

TEST_F(CloseAllDocumentsTest, snapshotIgnoresDocumentsOutsideItsSnapshot)
{
    auto* original = createDocument("CloseAllSnapshotOriginal");
    ASSERT_NE(original, nullptr);
    Gui::DocumentSetSnapshot snapshot;
    ASSERT_TRUE(snapshot.matches());

    auto* later = createDocument("CloseAllSnapshotLater");
    ASSERT_NE(later, nullptr);
    snapshot.beginSynchronousSave(later);
    snapshot.endSynchronousSave(later);
    snapshot.acceptChanges(later);

    EXPECT_FALSE(snapshot.matches());
    EXPECT_FALSE(snapshot.hasUnapprovedChanges());
}

TEST_F(CloseAllDocumentsTest, snapshotTracksPersistentContentAndFileNameChanges)
{
    auto* doc = createDocument("CloseAllSnapshotChanges");
    ASSERT_NE(doc, nullptr);
    Gui::DocumentSetSnapshot snapshot;
    ASSERT_TRUE(snapshot.matches());

    // No save observation yet: every state notification is unapproved.
    doc->signalFileChangeStateChanged()(*doc);
    EXPECT_TRUE(snapshot.hasUnapprovedChanges());
    snapshot.acceptChanges(doc);
    EXPECT_FALSE(snapshot.hasUnapprovedChanges());

    // During our own save, a notification without content or name changes is ours.
    snapshot.beginSynchronousSave(doc);
    doc->signalFileChangeStateChanged()(*doc);
    EXPECT_FALSE(snapshot.hasUnapprovedChanges());

    const auto tokens = doc->getPersistentFileChangeTokens();
    ASSERT_NE(doc->addObject("App::FeatureTest", "SnapshotTokenChange"), nullptr);
    ASSERT_NE(doc->getPersistentFileChangeTokens(), tokens);
    doc->signalFileChangeStateChanged()(*doc);
    EXPECT_TRUE(snapshot.hasUnapprovedChanges());
    snapshot.acceptChanges(doc);
    EXPECT_FALSE(snapshot.hasUnapprovedChanges());

    // Same persistent tokens, different destination: still a content change.
    snapshot.endSynchronousSave(doc);
    snapshot.beginSynchronousSave(doc);
    doc->FileName.setValue("/tmp/close-all-snapshot-renamed.FCStd");
    doc->signalFileChangeStateChanged()(*doc);
    EXPECT_TRUE(snapshot.hasUnapprovedChanges());
    snapshot.endSynchronousSave(doc);
}

class CloseAllDocumentsFixtureProbe: public CloseAllDocumentsTest
{
public:
    using CloseAllDocumentsTest::SetUp;
    using CloseAllDocumentsTest::SetUpTestSuite;
    using CloseAllDocumentsTest::TearDown;
    void TestBody() override
    {}
};

TEST(CloseAllDocumentsIsolationTest, setupClosesPreexistingModifiedDocument)
{
    CloseAllDocumentsFixtureProbe::SetUpTestSuite();
    auto& app = App::GetApplication();
    const auto name = app.getUniqueDocumentName("priorSuiteDocument");
    App::DocumentInitFlags flags;
    flags.createView = false;
    auto* document = app.newDocument(name.c_str(), nullptr, flags);
    ASSERT_NE(document, nullptr);
    const auto cleanup = qScopeGuard([&] {
        if (app.getDocument(name.c_str())) {
            EXPECT_TRUE(app.closeDocument(name.c_str()));
        }
    });
    document->addObject("App::FeatureTest", "UnsavedFeature");
    ASSERT_TRUE(Gui::Application::Instance->getDocument(document)->isModified());

    CloseAllDocumentsFixtureProbe fixture;
    fixture.SetUp();
    const auto teardown = qScopeGuard([&] { fixture.TearDown(); });
    EXPECT_EQ(app.getDocument(name.c_str()), nullptr);
}

}  // namespace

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
#include <QTimer>

#include <App/Application.h>
#include <App/Document.h>
#include <Gui/Application.h>
#include <Gui/Command.h>
#include <Gui/Document.h>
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
        ASSERT_TRUE(App::GetApplication().getDocuments().empty());
    }

    void TearDown() override
    {
        for (const auto& name : names) {
            App::GetApplication().closeDocument(name.c_str());
        }
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        preferences->SetBool("ConfirmAll", confirmAll);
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

    Gui::MainWindow* window {nullptr};
    std::vector<std::string> names;
    ParameterGrp::handle preferences;
    bool wasVisible {false};
    bool confirmAll {false};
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

TEST_F(CloseAllDocumentsTest, closesStableDocumentSetAfterDiscard)
{
    modifyDocument(createDocument("CloseAllStable"));
    SavePromptHandler prompt([](QMessageBox* box) { box->button(QMessageBox::Discard)->click(); });

    runCloseAll();

    EXPECT_EQ(prompt.prompts, 1);
    EXPECT_TRUE(App::GetApplication().getDocuments().empty());
}

}  // namespace

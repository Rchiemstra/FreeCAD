// SPDX-License-Identifier: LGPL-2.1-or-later

#include <gtest/gtest.h>

#include <QApplication>
#include <QCoreApplication>
#include <QDateTime>
#include <QDialog>
#include <QDialogButtonBox>
#include <QDir>
#include <QEvent>
#include <QFile>
#include <QFileInfo>
#include <QPointer>
#include <QScopeGuard>
#include <QStatusBar>
#include <QTemporaryDir>
#include <QTimer>
#include <QTreeWidget>

#include <App/Application.h>
#include <App/Document.h>
#include <App/FeatureTest.h>
#include <Gui/Application.h>
#include <Gui/Document.h>
#include <Gui/DocumentSaveFailureMessage.h>
#include <Gui/MainWindow.h>
#include <Gui/NotificationArea.h>
#include <src/App/InitApplication.h>

#include "CollaborationGuiTestHelpers.h"

#include <atomic>
#include <filesystem>
#include <stdexcept>
#include <string>

namespace
{

// The checkpoint runs on the saving owner thread after installation and before
// canonical metadata is updated; it never calls GUI code from that thread.
std::atomic<App::Document*> saveCheckpointDocument {nullptr};
std::atomic<int> saveCheckpointDeferred {-1};

void failPostSaveMaintenance(App::Internal::DocumentPostDurableSaveCheckpoint checkpoint)
{
    if (checkpoint == App::Internal::DocumentPostDurableSaveCheckpoint::BeforeProgramVersionUpdate) {
        throw std::runtime_error("test post-save maintenance failure");
    }
}

void observeInstalledSave(App::Internal::DocumentPostDurableSaveCheckpoint checkpoint)
{
    if (checkpoint != App::Internal::DocumentPostDurableSaveCheckpoint::BeforeProgramVersionUpdate) {
        return;
    }
    if (auto* document = saveCheckpointDocument.load()) {
        const auto result = document->externalFileChange({});
        saveCheckpointDeferred.store(!result.has_value() ? 1 : 0);
    }
}

class ExternalChangePromptHandler: public QObject
{
public:
    ExternalChangePromptHandler()
    {
        qApp->installEventFilter(this);
        auto* status = Gui::getMainWindow()->statusBar();
        connect(status, &QStatusBar::messageChanged, this, [this, status](const QString& message) {
            if (!message.contains(QStringLiteral("Your open document is unchanged."))) {
                return;
            }
            ++prompts;
            messages.append(message);
            EXPECT_EQ(QApplication::activeModalWidget(), nullptr);
            EXPECT_EQ(Gui::Application::Instance->checkExternalFileChanges(), 0)
                << "A notification shown during polling must not start another poll";
            // Allow identical messages for later file versions to emit messageChanged.
            QTimer::singleShot(0, this, [status] { status->clearMessage(); });
        });
    }

    ~ExternalChangePromptHandler() override { qApp->removeEventFilter(this); }

    int prompts {0};
    QStringList messages;

protected:
    bool eventFilter(QObject* watched, QEvent* event) override
    {
        auto* dialog = qobject_cast<QDialog*>(watched);
        if (event->type() == QEvent::Show && dialog &&
            (dialog->isModal() || dialog->windowTitle() == QStringLiteral("File changed on disk"))) {
            QPointer<QDialog> guardedDialog(dialog);
            QTimer::singleShot(0, this, [guardedDialog] {
                if (guardedDialog) {
                    ADD_FAILURE() << "Unexpected dialog: "
                                  << guardedDialog->windowTitle().toStdString();
                    guardedDialog->reject();
                }
            });
        }
        return QObject::eventFilter(watched, event);
    }
};

std::string saveFeatureDocument(const QTemporaryDir& directory,
                                const char* fileName,
                                int value)
{
    App::DocumentInitFlags flags;
    flags.createView = false;
    const std::string name =
        App::GetApplication().getUniqueDocumentName("externalChangeSource");
    auto* document = App::GetApplication().newDocument(name.c_str(), "source", flags);
    if (!document) {
        ADD_FAILURE() << "Could not create source document";
        return {};
    }
    auto* feature = document->addObject("App::FeatureTest", "Box");
    if (!feature) {
        ADD_FAILURE() << "Could not create source feature";
        return {};
    }
    static_cast<App::FeatureTest*>(feature)->Integer.setValue(value);
    Gui::Test::recomputeWithoutBlockingGui(*document);
    const std::string path = QDir(directory.path()).filePath(fileName).toStdString();
    const auto outcome = Gui::Test::saveAsWithOutcomeWithoutBlockingGui(
        *document, path.c_str(), false);
    if (!outcome.succeeded()) {
        ADD_FAILURE() << "Could not save source document: " << outcome.message;
    }
    if (!App::GetApplication().closeDocument(name.c_str())) {
        ADD_FAILURE() << "Could not close source document";
    }
    return path;
}

void replaceFileWithNewerVersion(const std::string& source,
                                 const std::string& destination,
                                 int secondsAhead)
{
    std::error_code error;
    std::filesystem::copy_file(source,
                               destination,
                               std::filesystem::copy_options::overwrite_existing,
                               error);
    ASSERT_FALSE(error) << error.message();
    QFile file(QString::fromStdString(destination));
    ASSERT_TRUE(file.open(QIODevice::ReadWrite));
    ASSERT_TRUE(file.setFileTime(QDateTime::currentDateTime().addSecs(secondsAhead),
                                 QFileDevice::FileModificationTime));
    file.close();
}

int featureValue(const std::string& documentName)
{
    auto* document = App::GetApplication().getDocument(documentName.c_str());
    if (!document) {
        return -1;
    }
    auto* object = document->getObject("Box");
    if (!object) {
        return -1;
    }
    return static_cast<App::FeatureTest*>(object)->Integer.getValue();
}

class DocumentExternalChangeTest: public ::testing::Test
{
protected:
    static void SetUpTestSuite()
    {
        qputenv("QT_QPA_PLATFORM", "offscreen");
        if (!QApplication::instance()) {
            static int argc = 1;
            static char executable[] = "DocumentExternalChange";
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
            EXPECT_EQ(Gui::Application::Instance->checkExternalFileChanges(), 0);
            new Gui::MainWindow();
        }
    }
};

TEST_F(DocumentExternalChangeTest, pollWarnsWithoutReloadingFullDocumentWhenFileChangedOnDisk)
{
    QTemporaryDir directory;
    ASSERT_TRUE(directory.isValid());
    const auto original = saveFeatureDocument(directory, "original.FCStd", 10);
    const auto newer = saveFeatureDocument(directory, "newer.FCStd", 99);
    ASSERT_FALSE(original.empty());
    ASSERT_FALSE(newer.empty());

    App::DocumentInitFlags flags;
    flags.createView = false;
    auto* document = App::GetApplication().openDocument(original.c_str(), flags);
    ASSERT_NE(document, nullptr);
    const std::string documentName = document->getName();
    const auto closeDocument = qScopeGuard([&] {
        if (App::GetApplication().getDocument(documentName.c_str())) {
            App::GetApplication().closeDocument(documentName.c_str());
        }
    });
    ASSERT_EQ(featureValue(documentName), 10);
    document->Label.setValue("External change example");
    QCoreApplication::processEvents();

    App::DocumentInitFlags unsavedFlags;
    unsavedFlags.createView = false;
    const std::string unsavedName =
        App::GetApplication().getUniqueDocumentName("externalChangeUnsaved");
    auto* unsaved = App::GetApplication().newDocument(
        unsavedName.c_str(), "unsaved", unsavedFlags);
    ASSERT_NE(unsaved, nullptr);
    const auto closeUnsaved = qScopeGuard([&] {
        if (App::GetApplication().getDocument(unsavedName.c_str())) {
            App::GetApplication().closeDocument(unsavedName.c_str());
        }
    });

    ExternalChangePromptHandler prompts;

    // Touching the file without changing its bytes must not prompt.
    QFile touched(QString::fromStdString(original));
    ASSERT_TRUE(touched.open(QIODevice::ReadWrite));
    ASSERT_TRUE(touched.setFileTime(QDateTime::currentDateTime().addSecs(20),
                                    QFileDevice::FileModificationTime));
    touched.close();
    EXPECT_EQ(Gui::Application::Instance->checkExternalFileChanges(), 0);
    EXPECT_EQ(prompts.prompts, 0);
    EXPECT_EQ(featureValue(documentName), 10);

    const auto* focusBefore = QApplication::focusWidget();
    replaceFileWithNewerVersion(newer, original, 30);
    ASSERT_EQ(Gui::Application::Instance->checkExternalFileChanges(), 1);
    EXPECT_EQ(featureValue(documentName), 10);
    ASSERT_EQ(prompts.prompts, 1);
    ASSERT_EQ(prompts.messages.size(), 1);
    EXPECT_TRUE(prompts.messages.front().contains(QString::fromStdString(original)));
    EXPECT_NE(prompts.messages.front().indexOf(QStringLiteral("open document is unchanged")), -1);
    EXPECT_EQ(QApplication::activeModalWidget(), nullptr);
    EXPECT_EQ(QApplication::focusWidget(), focusBefore);
    for (auto* box : Gui::getMainWindow()->findChildren<QDialogButtonBox*>()) {
        EXPECT_FALSE(box->isVisible());
    }

    // The existing notification panel retains the full path and message.
    auto* area = dynamic_cast<Gui::NotificationArea*>(
        Gui::getMainWindow()->statusBar()->findChild<QWidget*>(QStringLiteral("notificationArea")));
    ASSERT_NE(area, nullptr);
    auto* mainWindow = Gui::getMainWindow();
    const bool wasVisible = mainWindow->isVisible();
    const auto restoreVisibility = qScopeGuard([&] {
        if (!wasVisible) {
            mainWindow->hide();
        }
    });
    auto* panel = mainWindow->findChild<QWidget*>(QStringLiteral("Notifications"));
    ASSERT_NE(panel, nullptr);
    const bool panelWasHidden = panel->isHidden();
    const auto restorePanelVisibility = qScopeGuard([&] {
        if (panelWasHidden) {
            panel->hide();
        }
    });
    mainWindow->show();
    QCoreApplication::processEvents();
    area->showNotificationsPanel();
    QCoreApplication::processEvents();
    panel->show();
    QCoreApplication::processEvents();
    auto* list = panel->findChild<QTreeWidget*>();
    ASSERT_NE(list, nullptr);
    bool found = false;
    for (int i = 0; i < list->topLevelItemCount(); ++i) {
        auto* item = list->topLevelItem(i);
        if (item->text(1) == QStringLiteral("File changed on disk")
            && item->text(2).contains(QString::fromStdString(original))) {
            found = true;
        }
    }
    EXPECT_TRUE(found);
    EXPECT_NE(Gui::Application::Instance->getDocument(
                  App::GetApplication().getDocument(documentName.c_str())),
              nullptr);
}

TEST_F(DocumentExternalChangeTest, missingFileWarningPreservesDocumentAndUndo)
{
    QTemporaryDir directory;
    ASSERT_TRUE(directory.isValid());
    const auto original = saveFeatureDocument(directory, "original.FCStd", 10);
    ASSERT_FALSE(original.empty());

    App::DocumentInitFlags flags;
    flags.createView = false;
    auto* document = App::GetApplication().openDocument(original.c_str(), flags);
    ASSERT_NE(document, nullptr);
    const std::string documentName = document->getName();
    const auto closeDocument = qScopeGuard([&] {
        if (App::GetApplication().getDocument(documentName.c_str())) {
            App::GetApplication().closeDocument(documentName.c_str());
        }
    });

    document->openTransaction("local edit");
    static_cast<App::FeatureTest*>(document->getObject("Box"))->Integer.setValue(42);
    document->commitTransaction();
    const auto undoBefore = document->getAvailableUndos();
    ASSERT_GT(undoBefore, 0);

    ExternalChangePromptHandler prompts;
    ASSERT_TRUE(QFile::remove(QString::fromStdString(original)));
    ASSERT_EQ(Gui::Application::Instance->checkExternalFileChanges(), 1);
    EXPECT_EQ(Gui::Application::Instance->checkExternalFileChanges(), 0);
    EXPECT_EQ(prompts.prompts, 1);
    EXPECT_EQ(featureValue(documentName), 42);
    EXPECT_EQ(document->getAvailableUndos(), undoBefore);

    // Clear the prior status message before reporting another version.
    QCoreApplication::processEvents();
    // Invalid replacement bytes also produce a warning without opening them.
    QFile invalid(QString::fromStdString(original));
    ASSERT_TRUE(invalid.open(QIODevice::WriteOnly));
    ASSERT_GT(invalid.write("not a FreeCAD document"), 0);
    invalid.close();
    ASSERT_EQ(Gui::Application::Instance->checkExternalFileChanges(), 1);
    EXPECT_EQ(prompts.prompts, 2);
    EXPECT_EQ(featureValue(documentName), 42);
    EXPECT_EQ(document->getAvailableUndos(), undoBefore);

    QCoreApplication::processEvents();
    // A disabled notification area still leaves a visible status-bar warning.
    auto* area = Gui::getMainWindow()->statusBar()->findChild<QWidget*>(
        QStringLiteral("notificationArea"));
    ASSERT_NE(area, nullptr);
    area->setObjectName(QStringLiteral("notificationAreaTemporarilyUnavailable"));
    const auto restoreAreaName = qScopeGuard([&] {
        area->setObjectName(QStringLiteral("notificationArea"));
    });
    ASSERT_TRUE(invalid.open(QIODevice::WriteOnly | QIODevice::Truncate));
    ASSERT_GT(invalid.write("another invalid document"), 0);
    invalid.close();
    ASSERT_EQ(Gui::Application::Instance->checkExternalFileChanges(), 1);
    EXPECT_EQ(prompts.prompts, 3);
    EXPECT_EQ(featureValue(documentName), 42);
    EXPECT_EQ(document->getAvailableUndos(), undoBefore);
}

TEST_F(DocumentExternalChangeTest, warningIsSuppressedUntilNextChange)
{
    QTemporaryDir directory;
    ASSERT_TRUE(directory.isValid());
    const auto original = saveFeatureDocument(directory, "original.FCStd", 10);
    const auto newer = saveFeatureDocument(directory, "newer.FCStd", 99);
    const auto newest = saveFeatureDocument(directory, "newest.FCStd", 77);
    ASSERT_FALSE(original.empty());
    ASSERT_FALSE(newer.empty());
    ASSERT_FALSE(newest.empty());
    const auto backup = QDir(directory.path()).filePath("backup.FCStd").toStdString();
    ASSERT_TRUE(QFile::copy(QString::fromStdString(original),
                            QString::fromStdString(backup)));

    App::DocumentInitFlags flags;
    flags.createView = false;
    auto* document = App::GetApplication().openDocument(original.c_str(), flags);
    ASSERT_NE(document, nullptr);
    const std::string documentName = document->getName();
    const auto closeDocument = qScopeGuard([&] {
        if (App::GetApplication().getDocument(documentName.c_str())) {
            App::GetApplication().closeDocument(documentName.c_str());
        }
    });
    ASSERT_EQ(featureValue(documentName), 10);

    ExternalChangePromptHandler prompts;
    replaceFileWithNewerVersion(newer, original, 10);
    ASSERT_EQ(Gui::Application::Instance->checkExternalFileChanges(), 1);
    EXPECT_EQ(featureValue(documentName), 10);

    // The warning leaves the document unchanged and suppresses the same change.
    EXPECT_EQ(Gui::Application::Instance->checkExternalFileChanges(), 0);
    EXPECT_EQ(prompts.prompts, 1);

    // Clear the prior status message before reporting another version.
    QCoreApplication::processEvents();
    // A different external version prompts again.
    replaceFileWithNewerVersion(newest, original, 20);
    ASSERT_EQ(Gui::Application::Instance->checkExternalFileChanges(), 1);
    EXPECT_EQ(prompts.prompts, 2);
    EXPECT_EQ(featureValue(documentName), 10);
    EXPECT_EQ(Gui::Application::Instance->checkExternalFileChanges(), 0);
    EXPECT_EQ(prompts.prompts, 2);

    // Restoring the original bytes clears the acknowledged external signature.
    replaceFileWithNewerVersion(backup, original, 30);
    EXPECT_EQ(Gui::Application::Instance->checkExternalFileChanges(), 0);
    EXPECT_EQ(prompts.prompts, 2);

    // The previously acknowledged bytes prompt again after that reset.
    QCoreApplication::processEvents();
    replaceFileWithNewerVersion(newest, original, 40);
    ASSERT_EQ(Gui::Application::Instance->checkExternalFileChanges(), 1);
    EXPECT_EQ(prompts.prompts, 3);
    EXPECT_EQ(featureValue(documentName), 10);
}

TEST_F(DocumentExternalChangeTest, installedOwnSaveIsDeferredUntilMetadataCommit)
{
    QTemporaryDir directory;
    ASSERT_TRUE(directory.isValid());
    const auto original = saveFeatureDocument(directory, "original.FCStd", 10);
    const auto newer = saveFeatureDocument(directory, "newer.FCStd", 99);
    ASSERT_FALSE(original.empty());
    ASSERT_FALSE(newer.empty());

    App::DocumentInitFlags flags;
    flags.createView = false;
    auto* document = App::GetApplication().openDocument(original.c_str(), flags);
    ASSERT_NE(document, nullptr);
    const std::string name = document->getName();
    const auto closeDocument = qScopeGuard([&] {
        if (App::GetApplication().getDocument(name.c_str())) {
            App::GetApplication().closeDocument(name.c_str());
        }
    });
    document->openTransaction("local edit");
    static_cast<App::FeatureTest*>(document->getObject("Box"))->Integer.setValue(42);
    document->commitTransaction();
    const auto undoBefore = document->getAvailableUndos();
    ASSERT_GT(undoBefore, 0);
    ExternalChangePromptHandler prompts;

    saveCheckpointDeferred.store(-1);
    saveCheckpointDocument.store(document);
    App::Internal::setDocumentPostDurableSaveCheckpointHookForTesting(observeInstalledSave);
    const auto resetHook = qScopeGuard([] {
        App::Internal::setDocumentPostDurableSaveCheckpointHookForTesting(nullptr);
        saveCheckpointDocument.store(nullptr);
    });
    const auto outcome = Gui::Test::saveWithOutcomeWithoutBlockingGui(*document);
    App::Internal::setDocumentPostDurableSaveCheckpointHookForTesting(nullptr);
    saveCheckpointDocument.store(nullptr);

    EXPECT_EQ(outcome.disposition, App::DocumentSaveDisposition::Written);
    EXPECT_EQ(saveCheckpointDeferred.load(), 1)
        << "polling must defer after this document's bytes are installed";
    EXPECT_EQ(Gui::Application::Instance->checkExternalFileChanges(), 0);
    EXPECT_EQ(prompts.prompts, 0);
    EXPECT_EQ(featureValue(name), 42);
    EXPECT_EQ(document->getAvailableUndos(), undoBefore);

    // saveCopy is synchronous on the calling thread. Its start notification
    // lets the GUI poll deterministically without any cross-thread scheduling.
    auto* guiDocument = Gui::Application::Instance->getDocument(document);
    ASSERT_NE(guiDocument, nullptr);
    guiDocument->acknowledgeExternalFileChange("previously acknowledged");
    int duringCopy = -1;
    auto connection = document->signalStartSave.connect(
        [&](const App::Document&, const std::string&) {
            duringCopy = Gui::Application::Instance->checkExternalFileChanges();
        });
    const auto disconnect = qScopeGuard([&] { connection.disconnect(); });
    const auto copy = QDir(directory.path()).filePath("copy.FCStd").toStdString();
    EXPECT_TRUE(document->saveCopy(copy.c_str()));
    connection.disconnect();
    EXPECT_EQ(duringCopy, 0);
    EXPECT_EQ(guiDocument->acknowledgedExternalFileChangeSignature(), "previously acknowledged");
    EXPECT_EQ(featureValue(name), 42);
    EXPECT_EQ(document->getAvailableUndos(), undoBefore);

    // An existing post-install failure hook verifies the save marker retires
    // after late maintenance failures, once durable metadata is recorded.
    document->openTransaction("second local edit");
    static_cast<App::FeatureTest*>(document->getObject("Box"))->Integer.setValue(43);
    document->commitTransaction();
    const auto secondUndoCount = document->getAvailableUndos();
    App::Internal::setDocumentPostDurableSaveCheckpointHookForTesting(failPostSaveMaintenance);
    const auto warned = Gui::Test::saveWithOutcomeWithoutBlockingGui(*document);
    App::Internal::setDocumentPostDurableSaveCheckpointHookForTesting(nullptr);
    EXPECT_EQ(warned.disposition, App::DocumentSaveDisposition::Written);
    EXPECT_FALSE(warned.warnings.empty());
    const auto unchanged = document->externalFileChange({});
    ASSERT_TRUE(unchanged.has_value());
    EXPECT_TRUE(unchanged->second.empty());
    EXPECT_EQ(Gui::Application::Instance->checkExternalFileChanges(), 0);
    EXPECT_EQ(featureValue(name), 43);
    EXPECT_EQ(document->getAvailableUndos(), secondUndoCount);

    replaceFileWithNewerVersion(newer, original, 20);
    EXPECT_EQ(Gui::Application::Instance->checkExternalFileChanges(), 1);
    EXPECT_EQ(prompts.prompts, 1);
    EXPECT_EQ(featureValue(name), 43);
    EXPECT_EQ(document->getAvailableUndos(), secondUndoCount);

    // A conflicting save still refuses to replace the external version, and
    // retiring its marker must allow subsequent polls to see that version.
    document->openTransaction("edit after external change");
    static_cast<App::FeatureTest*>(document->getObject("Box"))->Integer.setValue(44);
    document->commitTransaction();
    const auto conflictUndoCount = document->getAvailableUndos();
    const auto conflict = Gui::Test::saveWithOutcomeWithoutBlockingGui(*document);
    EXPECT_EQ(conflict.disposition, App::DocumentSaveDisposition::Failed);
    EXPECT_EQ(conflict.errorCode, "DESTINATION_CHANGED");
    const auto changed = document->externalFileChange({});
    ASSERT_TRUE(changed.has_value());
    EXPECT_FALSE(changed->second.empty());
    EXPECT_EQ(Gui::Application::Instance->checkExternalFileChanges(), 0);
    EXPECT_EQ(prompts.prompts, 1);
    EXPECT_EQ(featureValue(name), 44);
    EXPECT_EQ(document->getAvailableUndos(), conflictUndoCount);
    QFile disk(QString::fromStdString(original));
    QFile expected(QString::fromStdString(newer));
    ASSERT_TRUE(disk.open(QIODevice::ReadOnly));
    ASSERT_TRUE(expected.open(QIODevice::ReadOnly));
    EXPECT_EQ(disk.readAll(), expected.readAll());
}

TEST_F(DocumentExternalChangeTest, saveConflictMessageAndPreservesBothVersions)
{
    QTemporaryDir directory;
    ASSERT_TRUE(directory.isValid());
    const auto original = saveFeatureDocument(directory, "original.FCStd", 10);
    const auto newer = saveFeatureDocument(directory, "newer.FCStd", 99);
    App::DocumentInitFlags flags;
    flags.createView = false;
    auto* document = App::GetApplication().openDocument(original.c_str(), flags);
    ASSERT_NE(document, nullptr);
    const std::string name = document->getName();
    const auto closeDocument = qScopeGuard([&] {
        if (App::GetApplication().getDocument(name.c_str())) {
            App::GetApplication().closeDocument(name.c_str());
        }
    });
    document->openTransaction("local edit");
    static_cast<App::FeatureTest*>(document->getObject("Box"))->Integer.setValue(42);
    document->commitTransaction();
    const auto undoBefore = document->getAvailableUndos();
    replaceFileWithNewerVersion(newer, original, 20);

    const auto outcome = Gui::Test::saveWithOutcomeWithoutBlockingGui(*document);
    ASSERT_EQ(outcome.errorCode, "DESTINATION_CHANGED");
    const auto documentName = QString::fromStdString(name);
    const auto conflictMessage
        = QStringLiteral("Save of document '%1' was cancelled because the file changed on disk. Use Save As to preserve both versions.")
              .arg(documentName);
    EXPECT_EQ(Gui::documentSaveFailureMessage(documentName, &outcome, false), conflictMessage);
    EXPECT_EQ(
        Gui::documentSaveFailureMessage(documentName, &outcome, true),
        conflictMessage + QStringLiteral(" Close without saving?")
    );
    App::DocumentSaveOutcome genericOutcome;
    genericOutcome.errorCode = "OTHER_ERROR";
    EXPECT_EQ(
        Gui::documentSaveFailureMessage(documentName, &genericOutcome, false),
        QStringLiteral("Save of document '%1' failed.").arg(documentName)
    );
    EXPECT_EQ(
        Gui::documentSaveFailureMessage(documentName, nullptr, true),
        QStringLiteral("Failed to save document '%1'. Close without saving?").arg(documentName)
    );
    EXPECT_EQ(featureValue(name), 42);
    EXPECT_EQ(document->getAvailableUndos(), undoBefore);
    QFile disk(QString::fromStdString(original));
    QFile expected(QString::fromStdString(newer));
    ASSERT_TRUE(disk.open(QIODevice::ReadOnly));
    ASSERT_TRUE(expected.open(QIODevice::ReadOnly));
    EXPECT_EQ(disk.readAll(), expected.readAll());
}

}  // namespace

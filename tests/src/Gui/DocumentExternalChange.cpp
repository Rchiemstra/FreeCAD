// SPDX-License-Identifier: LGPL-2.1-or-later

#include <gtest/gtest.h>

#include <QAbstractButton>
#include <QApplication>
#include <QCoreApplication>
#include <QDateTime>
#include <QDialog>
#include <QDir>
#include <QEvent>
#include <QFile>
#include <QFileInfo>
#include <QMessageBox>
#include <QScopeGuard>
#include <QTemporaryDir>
#include <QTimer>
#include <QtTest/QTest>

#include <App/Application.h>
#include <App/Document.h>
#include <App/FeatureTest.h>
#include <Gui/Application.h>
#include <Gui/Document.h>
#include <Gui/MainWindow.h>
#include <src/App/InitApplication.h>

#include "CollaborationGuiTestHelpers.h"

#include <filesystem>
#include <string>

namespace
{

class ExternalChangePromptHandler: public QObject
{
public:
    enum class Answer
    {
        Yes,
        No
    };

    explicit ExternalChangePromptHandler(Answer initial)
        : answer(initial)
    {
        qApp->installEventFilter(this);
    }

    ~ExternalChangePromptHandler() override
    {
        qApp->removeEventFilter(this);
    }

    Answer answer;
    int prompts {0};
    QStringList titles;
    QStringList messages;

protected:
    bool eventFilter(QObject* watched, QEvent* event) override
    {
        auto* dialog = qobject_cast<QDialog*>(watched);
        if (event->type() == QEvent::Show && dialog && dialog->isModal()) {
            QTimer::singleShot(0, dialog, [this, dialog] {
                auto* box = qobject_cast<QMessageBox*>(dialog);
                if (!box) {
                    ADD_FAILURE() << "Unexpected modal dialog: "
                                  << dialog->windowTitle().toStdString();
                    dialog->reject();
                    return;
                }
                ++prompts;
                titles.append(box->windowTitle());
                messages.append(box->text());
                const auto button = answer == Answer::Yes ? QMessageBox::Yes
                                                          : QMessageBox::No;
                if (auto* target = box->button(button)) {
                    target->click();
                }
                else {
                    box->reject();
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

bool waitForFeatureValue(const std::string& documentName, int expected)
{
    return QTest::qWaitFor([&] { return featureValue(documentName) == expected; }, 5000);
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
            new Gui::MainWindow();
        }
    }
};

TEST_F(DocumentExternalChangeTest, reopenReloadsFullDocumentFromDisk)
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

    ExternalChangePromptHandler prompts(ExternalChangePromptHandler::Answer::No);
    replaceFileWithNewerVersion(newer, original, 10);

    auto* reloaded = Gui::Application::Instance->reopen(
        App::GetApplication().getDocument(documentName.c_str()));
    ASSERT_NE(reloaded, nullptr);
    EXPECT_EQ(featureValue(documentName), 99);
    EXPECT_NE(Gui::Application::Instance->getDocument(reloaded), nullptr);
}

TEST_F(DocumentExternalChangeTest, timerPromptsAndReloadsFullDocumentWhenFileChangedOnDisk)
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

    ExternalChangePromptHandler prompts(ExternalChangePromptHandler::Answer::Yes);

    // Touching the file without changing its bytes must not prompt.
    QFile touched(QString::fromStdString(original));
    ASSERT_TRUE(touched.open(QIODevice::ReadWrite));
    ASSERT_TRUE(touched.setFileTime(QDateTime::currentDateTime().addSecs(20),
                                    QFileDevice::FileModificationTime));
    touched.close();
    QTest::qWait(1300);
    EXPECT_EQ(prompts.prompts, 0);
    EXPECT_EQ(featureValue(documentName), 10);

    replaceFileWithNewerVersion(newer, original, 30);
    ASSERT_TRUE(waitForFeatureValue(documentName, 99));
    ASSERT_EQ(prompts.prompts, 1);
    ASSERT_EQ(prompts.titles.size(), 1);
    EXPECT_NE(prompts.titles.front().indexOf(QStringLiteral("changed on disk")), -1);
    ASSERT_EQ(prompts.messages.size(), 1);
    EXPECT_NE(prompts.messages.front().indexOf(QStringLiteral("Reload it?")), -1);
    EXPECT_NE(Gui::Application::Instance->getDocument(
                  App::GetApplication().getDocument(documentName.c_str())),
              nullptr);
}

TEST_F(DocumentExternalChangeTest, missingFileReloadFailureIsAcknowledged)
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

    ExternalChangePromptHandler prompts(ExternalChangePromptHandler::Answer::Yes);
    ASSERT_TRUE(QFile::remove(QString::fromStdString(original)));
    ASSERT_TRUE(QTest::qWaitFor([&] { return prompts.prompts == 1; }, 5000));
    QTest::qWait(1300);
    EXPECT_EQ(prompts.prompts, 1);
}

TEST_F(DocumentExternalChangeTest, decliningReloadSuppressesRepeatUntilNextChange)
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

    ExternalChangePromptHandler prompts(ExternalChangePromptHandler::Answer::No);
    replaceFileWithNewerVersion(newer, original, 10);
    ASSERT_TRUE(QTest::qWaitFor([&] { return prompts.prompts == 1; }, 5000));
    EXPECT_EQ(featureValue(documentName), 10);

    // Declining keeps the document unchanged and suppresses the same change.
    QTest::qWait(1300);
    EXPECT_EQ(prompts.prompts, 1);

    // A different external version prompts again.
    replaceFileWithNewerVersion(newest, original, 20);
    ASSERT_TRUE(QTest::qWaitFor([&] { return prompts.prompts == 2; }, 5000));
    EXPECT_EQ(featureValue(documentName), 10);
    QTest::qWait(1300);
    EXPECT_EQ(prompts.prompts, 2);

    // Restoring the original bytes clears the acknowledged external signature.
    replaceFileWithNewerVersion(backup, original, 30);
    QTest::qWait(1300);
    EXPECT_EQ(prompts.prompts, 2);

    // The previously acknowledged bytes prompt again after that reset.
    prompts.answer = ExternalChangePromptHandler::Answer::Yes;
    replaceFileWithNewerVersion(newest, original, 40);
    ASSERT_TRUE(waitForFeatureValue(documentName, 77));
    EXPECT_EQ(prompts.prompts, 3);
}

}  // namespace

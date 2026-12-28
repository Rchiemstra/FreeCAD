// SPDX-License-Identifier: LGPL-2.1-or-later

#include <gtest/gtest.h>
#include <Base/CrashReporter/Writer.h>
#define FC_OS_MACOSX 1
#include "App/ProgramOptionsUtilities.h"

#include <src/App/InitApplication.h>
#include <src/TimeScale.h>

#include <App/Application.h>
#include <App/Document.h>
#include <App/DocumentCollaborationService.h>
#include <App/DocumentLifetimeSnapshot.h>
#include <App/MainThreadSignal.h>
#include <App/TranslationQtBridge.h>
#include <Base/Translation.h>
#include <Base/PyObjectBase.h>
#include <stdexcept>
#include <Base/Exception.h>
#include <Base/Interpreter.h>

#include <QCoreApplication>
#include <QEvent>
#include <QEventLoop>
#include <QTimer>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QProcess>
#include <QProcessEnvironment>
#include <QScopeGuard>
#include <QTemporaryDir>

#include <algorithm>
#include <chrono>
#include <future>
#include <memory>
#include <filesystem>
#include <initializer_list>
#include <list>
#include <string>
#include <utility>
#include <vector>


using namespace App::Util;

using Spr = std::pair<std::string, std::string>;


class ApplicationTest: public ::testing::Test
{
protected:
    static void SetUpTestSuite()
    {
        tests::initApplication();
    }
};

TEST_F(ApplicationTest, crashReporterInstalled)
{
    EXPECT_FALSE(Base::CrashReporter::Writer::crashReportFilePath().empty());
}

TEST_F(ApplicationTest, fCustomSyntaxLookup)
{
    Spr res {customSyntax("-display")};
    Spr exp {"display", "null"};
    EXPECT_EQ(res, exp);
};
TEST_F(ApplicationTest, fCustomSyntaxMac)
{
    Spr res {customSyntax("-psn_stuff")};
    Spr exp {"psn", "stuff"};
    EXPECT_EQ(res, exp);
};
TEST_F(ApplicationTest, fCustomSyntaxWidgetCount)
{
    Spr res {customSyntax("-widgetcount")};
    Spr exp {"widgetcount", ""};
    EXPECT_EQ(res, exp);
}
TEST_F(ApplicationTest, fCustomSyntaxNotFound)
{
    Spr res {customSyntax("-displayx")};
    Spr exp {"", ""};
    EXPECT_EQ(res, exp);
};
TEST_F(ApplicationTest, fCustomSyntaxAmpersand)
{
    Spr res {customSyntax("@freddie")};
    Spr exp {"response-file", "freddie"};
    EXPECT_EQ(res, exp);
};
TEST_F(ApplicationTest, fCustomSyntaxEmptyIn)
{
    Spr res {customSyntax("")};
    Spr exp {"", ""};
    EXPECT_EQ(res, exp);
};

TEST(ApplicationCommandLineTest, QueuedTranslatorOperationsReleasePromises)
{
    using namespace std::chrono_literals;
    int argc = 1;
    char executable[] = "App_tests_run";
    char* argv[] = {executable, nullptr};
    std::unique_ptr<QCoreApplication> application;
    if (!QCoreApplication::instance()) {
        application = std::make_unique<QCoreApplication>(argc, argv);
    }

    constexpr auto childMarker = "FREECAD_TEST_TRANSLATOR_QUEUE_CHILD";
    if (!qEnvironmentVariableIsSet(childMarker)) {
        QTemporaryDir directory;
        ASSERT_TRUE(directory.isValid());
        auto environment = QProcessEnvironment::systemEnvironment();
        environment.insert(QString::fromLatin1(childMarker), QStringLiteral("1"));
        for (const auto* name : {"HOME", "FREECAD_USER_HOME", "FREECAD_USER_DATA", "FREECAD_USER_TEMP"}) {
            environment.insert(QString::fromLatin1(name), directory.path());
        }
        environment.remove(QStringLiteral("GTEST_TOTAL_SHARDS"));
        environment.remove(QStringLiteral("GTEST_SHARD_INDEX"));
        environment.remove(QStringLiteral("GTEST_SHARD_STATUS_FILE"));
        QProcess child;
        child.setProcessEnvironment(environment);
        child.start(QCoreApplication::applicationFilePath(),
                    {QStringLiteral("--gtest_filter=ApplicationCommandLineTest.QueuedTranslatorOperationsReleasePromises")});
        ASSERT_TRUE(child.waitForStarted());
        if (!child.waitForFinished(
            static_cast<int>(tests::scaledTimeout(std::chrono::seconds(15)).count()))) {
            child.kill();
            child.waitForFinished();
            FAIL() << "Normal queued translation test did not finish";
        }
        auto output = child.readAllStandardOutput() + child.readAllStandardError();
        ASSERT_EQ(child.exitStatus(), QProcess::NormalExit) << output.toStdString();
        EXPECT_EQ(child.exitCode(), 0) << output.toStdString();
        EXPECT_TRUE(output.contains("[  PASSED  ] 1 test.")) << output.toStdString();
        return;
    }

    tests::initApplication();
    ASSERT_FALSE(App::MainThreadSignalConfig::hasHooks());
    using App::TranslationQtBridgeDetail::queueOnObject;
    QObject receiver;
    bool invoked = false;
    auto result = queueOnObject(&receiver, [&invoked] { invoked = true; return true; });
    ASSERT_EQ(result.wait_for(0s), std::future_status::timeout);
    QCoreApplication::sendPostedEvents(&receiver, QEvent::MetaCall);
    ASSERT_EQ(result.wait_for(0s), std::future_status::ready);
    EXPECT_TRUE(result.get());
    EXPECT_TRUE(invoked);

    auto failure = queueOnObject(&receiver, []() -> bool { throw std::runtime_error("queued failure"); });
    QCoreApplication::sendPostedEvents(&receiver, QEvent::MetaCall);
    ASSERT_EQ(failure.wait_for(0s), std::future_status::ready);
    EXPECT_THROW(failure.get(), std::runtime_error);

    std::future<bool> cancelled;
    invoked = false;
    {
        QObject localReceiver;
        cancelled = queueOnObject(&localReceiver, [&invoked] { invoked = true; return true; });
        ASSERT_EQ(cancelled.wait_for(0s), std::future_status::timeout);
    }
    EXPECT_FALSE(invoked);
    ASSERT_EQ(cancelled.wait_for(0s), std::future_status::ready);
    EXPECT_FALSE(cancelled.get());

    QTemporaryDir directory;
    ASSERT_TRUE(directory.isValid());
    const auto missingFile = directory.filePath(QStringLiteral("absent.qm")).toStdString();
    QEventLoop loop;
    auto normal = std::async(std::launch::async, [&loop, missingFile] {
        const bool installed = Base::Translation::installTranslator(missingFile);
        const bool removed = Base::Translation::removeTranslators({});
        QMetaObject::invokeMethod(&loop, &QEventLoop::quit, Qt::QueuedConnection);
        return !installed && removed;
    });
    QTimer::singleShot(5000, &loop, &QEventLoop::quit);
    if (normal.wait_for(0s) != std::future_status::ready) {
        loop.exec();
    }
    ASSERT_EQ(normal.wait_for(5s), std::future_status::ready);
    EXPECT_TRUE(normal.get());

    QCoreApplication* app = QCoreApplication::instance();
    ASSERT_NE(app, nullptr);
    struct SwallowAppMetaCall final : QObject
    {
        QObject* target;
        int swallowed = 0;

        explicit SwallowAppMetaCall(QObject* targetObject)
            : target(targetObject)
        {}

        bool eventFilter(QObject* watched, QEvent* event) override
        {
            if (watched == target && event->type() == QEvent::MetaCall) {
                ++swallowed;
                return true;
            }
            return QObject::eventFilter(watched, event);
        }
    };
    auto expectCancelled = [app](auto operation) {
        SwallowAppMetaCall filter(app);
        app->installEventFilter(&filter);
        auto removeFilter = qScopeGuard([app, &filter] {
            app->removeEventFilter(&filter);
        });

        bool timedOut = false;
        QEventLoop cancelLoop;
        QTimer timeout;
        timeout.setSingleShot(true);
        QObject::connect(&timeout, &QTimer::timeout, &cancelLoop, [&cancelLoop, &timedOut] {
            timedOut = true;
            cancelLoop.quit();
        });
        auto result = std::async(
            std::launch::async,
            [&cancelLoop, operation = std::move(operation)]() mutable {
                auto quitLoop = qScopeGuard([&cancelLoop] {
                    QMetaObject::invokeMethod(&cancelLoop, &QEventLoop::quit, Qt::QueuedConnection);
                });
                return operation();
            }
        );
        timeout.start(5000);
        if (result.wait_for(0s) != std::future_status::ready) {
            cancelLoop.exec();
        }
        timeout.stop();
        ASSERT_FALSE(timedOut);
        ASSERT_EQ(result.wait_for(5s), std::future_status::ready);
        EXPECT_EQ(filter.swallowed, 1);
        EXPECT_FALSE(result.get());
    };

    ASSERT_NO_FATAL_FAILURE(expectCancelled([missingFile] {
        return Base::Translation::installTranslator(missingFile);
    }));
    ASSERT_NO_FATAL_FAILURE(expectCancelled([] {
        return Base::Translation::removeTranslators({});
    }));
}

TEST(ApplicationCommandLineTest, ResponseFileKeepsBackingStringAlive)
{
    QTemporaryDir directory;
    ASSERT_TRUE(directory.isValid());
    QFile response(directory.filePath(QStringLiteral("version.rsp")));
    ASSERT_TRUE(response.open(QIODevice::WriteOnly));
    // Force heap storage so a tokenizer backed by a temporary string fails.
    const QByteArray contents = "--version" + QByteArray(512, ' ') + "\r\n";
    ASSERT_EQ(response.write(contents), contents.size());
    response.close();

    auto environment = QProcessEnvironment::systemEnvironment();
    for (const auto* name : {"FREECAD_USER_HOME", "FREECAD_USER_DATA", "FREECAD_USER_TEMP"}) {
        environment.insert(QString::fromLatin1(name), directory.path());
    }
    for (const auto& arguments : {QStringList {QStringLiteral("--version")},
                                  QStringList {QStringLiteral("--response-file"),
                                               QStringLiteral("version.rsp")},
                                  QStringList {QStringLiteral("@version.rsp")}}) {
        SCOPED_TRACE(arguments.join(' ').toStdString());
        QProcess process;
        process.setWorkingDirectory(directory.path());
        process.setProcessEnvironment(environment);
        process.start(QString::fromUtf8(FREECAD_CMD_PATH), arguments);
        ASSERT_TRUE(process.waitForStarted());
        process.closeWriteChannel();
        ASSERT_TRUE(process.waitForFinished(
            static_cast<int>(tests::scaledTimeout(std::chrono::seconds(30)).count())));
        const auto output = process.readAllStandardOutput();
        const auto errors = process.readAllStandardError();
        EXPECT_EQ(process.exitStatus(), QProcess::NormalExit);
        EXPECT_EQ(process.exitCode(), 0) << errors.toStdString();
        EXPECT_TRUE(output.startsWith("FreeCAD ")) << output.toStdString();
        EXPECT_TRUE(output.contains(" Revision: ")) << output.toStdString();
        EXPECT_TRUE(errors.isEmpty()) << errors.toStdString();
    }
}

TEST(ApplicationCommandLineTest, ResponseFileHelpMatchesDirectHelp)
{
    QTemporaryDir directory;
    ASSERT_TRUE(directory.isValid());
    QFile response(directory.filePath(QStringLiteral("help.rsp")));
    ASSERT_TRUE(response.open(QIODevice::WriteOnly));
    const QByteArray contents = "--help\n";
    ASSERT_EQ(response.write(contents), contents.size());
    response.close();

    auto environment = QProcessEnvironment::systemEnvironment();
    for (const auto* name : {"FREECAD_USER_HOME", "FREECAD_USER_DATA", "FREECAD_USER_TEMP"}) {
        environment.insert(QString::fromLatin1(name), directory.path());
    }

    struct Result {
        QProcess::ExitStatus exitStatus;
        int exitCode;
        QByteArray output;
        QByteArray errors;
    };
    auto run = [&](const QStringList& arguments) {
        QProcess process;
        process.setWorkingDirectory(directory.path());
        process.setProcessEnvironment(environment);
        process.start(QString::fromUtf8(FREECAD_CMD_PATH), arguments);
        EXPECT_TRUE(process.waitForStarted());
        process.closeWriteChannel();
        EXPECT_TRUE(process.waitForFinished(
            static_cast<int>(tests::scaledTimeout(std::chrono::seconds(30)).count())));
        return Result {process.exitStatus(),
                       process.exitCode(),
                       process.readAllStandardOutput(),
                       process.readAllStandardError()};
    };

    const auto direct = run({QStringLiteral("--help")});
    EXPECT_EQ(direct.exitStatus, QProcess::NormalExit);
    EXPECT_EQ(direct.exitCode, 0) << direct.errors.toStdString();
    EXPECT_TRUE(direct.output.contains("Usage: ")) << direct.output.toStdString();
    EXPECT_TRUE(QString::fromUtf8(direct.output).simplified().contains(
        QStringLiteral("FreeCADCmd script.py --pass other.py"))) << direct.output.toStdString();

    for (const auto& arguments : {QStringList {QStringLiteral("--response-file"),
                                             QStringLiteral("help.rsp")},
                                  QStringList {QStringLiteral("@help.rsp")},
                                  QStringList {QStringLiteral("--help"),
                                               QStringLiteral("--response-file"),
                                               QStringLiteral("missing.rsp")}}) {
        SCOPED_TRACE(arguments.join(' ').toStdString());
        const auto result = run(arguments);
        EXPECT_EQ(result.exitStatus, direct.exitStatus);
        EXPECT_EQ(result.exitCode, direct.exitCode);
        EXPECT_EQ(result.output, direct.output);
        EXPECT_EQ(result.errors, direct.errors);
    }
}

namespace
{
QString consoleExecutable()
{
#if defined(__linux__)
    std::error_code error;
    const auto testExecutable = std::filesystem::read_symlink("/proc/self/exe", error);
    if (!error) {
        // A relinked test runner can live beside a relinked FreeCAD executable.
        const auto sibling = testExecutable.parent_path().parent_path() / "bin"
            / std::filesystem::path(FREECAD_CMD_PATH).filename();
        if (std::filesystem::is_regular_file(sibling, error)) {
            return QString::fromStdU16String(sibling.u16string());
        }
    }
#endif
    return QString::fromUtf8(FREECAD_CMD_PATH);
}

void expectConsoleShutdown(const QString& executable)
{
    QTemporaryDir directory;
    ASSERT_TRUE(directory.isValid());
    auto environment = QProcessEnvironment::systemEnvironment();
    for (const auto* name : {"FREECAD_USER_HOME", "FREECAD_USER_DATA", "FREECAD_USER_TEMP"}) {
        environment.insert(QString::fromLatin1(name), directory.path());
    }
    QProcess process;
    process.setWorkingDirectory(directory.path());
    process.setProcessEnvironment(environment);
    process.start(executable, {QStringLiteral("-c")});
    ASSERT_TRUE(process.waitForStarted());
    const QByteArray commands =
        "import FreeCAD\n"
        "exec(\"class ShutdownObserver:\\n"
        "    def slotDeletedDocument(self, doc):\\n"
        "        print('Shutdown closed ' + doc.Name, flush=True)\")\n"
        "observer = ShutdownObserver()\n"
        "FreeCAD.addDocumentObserver(observer)\n"
        "first = FreeCAD.newDocument('ShutdownFirst')\n"
        "second = FreeCAD.newDocument('ShutdownSecond')\n"
        "first.addObject('App::FeatureTest', 'Feature').Integer = 42\n";
    ASSERT_EQ(process.write(commands), commands.size());
    process.closeWriteChannel();
    ASSERT_TRUE(process.waitForFinished(
        static_cast<int>(tests::scaledTimeout(std::chrono::seconds(30)).count())));
    const auto output = process.readAllStandardOutput();
    const auto errors = process.readAllStandardError();
    ASSERT_EQ(process.exitStatus(), QProcess::NormalExit) << errors.toStdString();
    ASSERT_EQ(process.exitCode(), 0) << errors.toStdString();
    EXPECT_TRUE(output.contains("Shutdown closed ShutdownFirst")) << output.toStdString();
    EXPECT_TRUE(output.contains("Shutdown closed ShutdownSecond")) << output.toStdString();
}
}  // namespace

TEST(ApplicationCommandLineTest, EndOfInputClosesOpenDocuments)
{
    expectConsoleShutdown(consoleExecutable());
}

#if defined(__linux__)
TEST(ApplicationCommandLineTest, GuiExecutableInConsoleModeClosesOpenDocuments)
{
    const auto executable = QFileInfo(consoleExecutable()).dir().filePath(QStringLiteral("FreeCAD"));
    if (!QFileInfo(executable).isExecutable()) {
        GTEST_SKIP() << "The GUI executable is unavailable in this build";
    }
    expectConsoleShutdown(executable);
}
#endif

// Exercise public creation with faults in the actual constructor, in one process.
TEST_F(ApplicationTest, ConstructorFailureCleansOwnedResourcesAndAllowsRetry)
{
    auto& app = App::GetApplication();
    App::DocumentInitFlags flags;
    flags.createView = false;
    struct Probe {
        int target;
        int reached = 0;
        bool simulateConflict = false;
        bool pathStateCorrect = false;
        std::string conflict;
        std::string created;
        const App::DocumentCollaborationService* service = nullptr;
        std::shared_ptr<App::Internal::CollaborationServiceLifetimeGate> gate;
        PyObject* wrapper = nullptr;
    };
    const auto name = app.getUniqueDocumentName("constructionFailure");
    const auto reset = qScopeGuard([&] {
        App::Internal::setDocumentConstructionTestHook(nullptr, nullptr);
        App::Internal::setDocumentConstructionDirectoryOutcomeForTesting(0);
        if (app.getDocument(name.c_str())) app.closeDocument(name.c_str());
    });
    for (int scenario = 0; scenario != 6; ++scenario) {
        Probe probe {scenario == 5 ? 4 : scenario + 1};
        probe.simulateConflict = scenario == 5;
        const auto before = App::Internal::documentConstructionLifetimeCountForTesting();
        App::Internal::setDocumentConstructionTestHook(
            [](App::Document& doc, int stage, const char* path, void* context) {
                auto& p = *static_cast<Probe*>(context);
                if (stage == 1) {
                    p.service = &doc.collaborationService();
                    p.gate = App::Internal::documentConstructionGateForTesting(doc);
                }
                if (stage == 2) p.wrapper = doc.getPyObject();
                if (stage == 6 && p.simulateConflict && p.conflict.empty()) {
                    p.conflict = path;
                    App::Internal::setDocumentConstructionDirectoryOutcomeForTesting(1);
                }
                if ((stage == 4 || stage == 5) && path) {
                    p.created = path;
                    p.pathStateCorrect = stage == 4 ? doc.TransientDir.getStrValue().empty()
                                                    : doc.TransientDir.getStrValue() == path;
                }
                if (stage == p.target) {
                    p.reached = stage;
                    throw std::runtime_error("injected constructor failure");
                }
            }, &probe);
        EXPECT_THROW(app.newDocument(name.c_str(), "failure", flags), std::runtime_error);
        App::Internal::setDocumentConstructionTestHook(nullptr, nullptr);
        EXPECT_EQ(probe.reached, probe.target);
        EXPECT_EQ(app.getDocument(name.c_str()), nullptr);
        EXPECT_EQ(App::Internal::documentConstructionLifetimeCountForTesting(), before);
        ASSERT_NE(probe.service, nullptr);
        EXPECT_FALSE(App::Internal::documentConstructionRegisteredForTesting(probe.service));
        ASSERT_TRUE(probe.gate);
        {
            std::lock_guard guard(probe.gate->mutex);
            EXPECT_TRUE(probe.gate->sealed);
            EXPECT_EQ(probe.gate->document, nullptr);
        }
        if (probe.wrapper) {
            Base::PyGILStateLocker gil;
            EXPECT_FALSE(static_cast<Base::PyObjectBase*>(probe.wrapper)->isValid());
            Py_DECREF(probe.wrapper);
        }
        if (probe.target >= 4) {
            ASSERT_FALSE(probe.created.empty());
            EXPECT_TRUE(probe.pathStateCorrect);
            EXPECT_FALSE(QFile::exists(QString::fromStdString(probe.created)));
        }
        if (probe.simulateConflict) {
            ASSERT_FALSE(probe.conflict.empty());
            EXPECT_NE(probe.conflict, probe.created);
        }
        auto* next = app.newDocument(name.c_str(), "retry", flags);
        ASSERT_NE(next, nullptr);
        EXPECT_EQ(app.getDocument(name.c_str()), next);
        const auto owned = QString::fromStdString(next->TransientDir.getStrValue());
        ASSERT_FALSE(owned.isEmpty());
        EXPECT_TRUE(QFile::exists(owned));
        app.closeDocument(name.c_str());
        EXPECT_FALSE(QFile::exists(owned));
        EXPECT_EQ(app.getDocument(name.c_str()), nullptr);
        EXPECT_EQ(App::Internal::documentConstructionLifetimeCountForTesting(), before);
    }

    // A lost atomic claim must retry even when construction ultimately succeeds.
    Probe conflict {0};
    conflict.simulateConflict = true;
    App::Internal::setDocumentConstructionTestHook(
        [](App::Document&, int stage, const char* path, void* context) {
            auto& p = *static_cast<Probe*>(context);
            if (stage == 6 && p.conflict.empty()) {
                p.conflict = path;
                App::Internal::setDocumentConstructionDirectoryOutcomeForTesting(1);
            }
        }, &conflict);
    auto* doc = app.newDocument(name.c_str(), "conflict retry", flags);
    App::Internal::setDocumentConstructionTestHook(nullptr, nullptr);
    ASSERT_NE(doc, nullptr);
    const auto owned = QString::fromStdString(doc->TransientDir.getStrValue());
    ASSERT_FALSE(conflict.conflict.empty());
    ASSERT_FALSE(owned.isEmpty());
    EXPECT_NE(owned, QString::fromStdString(conflict.conflict));
    EXPECT_TRUE(QFile::exists(owned));
    app.closeDocument(name.c_str());
    EXPECT_FALSE(QFile::exists(owned));

    // An ordinary mkdir error must not claim the path or retry as a collision.
    Probe error {0};
    App::Internal::setDocumentConstructionTestHook(
        [](App::Document&, int stage, const char* path, void* context) {
            auto& p = *static_cast<Probe*>(context);
            if (stage == 6) {
                ++p.reached;
                p.conflict = path;
                App::Internal::setDocumentConstructionDirectoryOutcomeForTesting(2);
            }
        }, &error);
    doc = app.newDocument(name.c_str(), "mkdir error", flags);
    App::Internal::setDocumentConstructionTestHook(nullptr, nullptr);
    ASSERT_NE(doc, nullptr);
    EXPECT_EQ(error.reached, 1);
    EXPECT_TRUE(doc->TransientDir.getStrValue().empty());
    app.closeDocument(name.c_str());
    doc = app.newDocument(name.c_str(), "healthy", flags);
    ASSERT_NE(doc, nullptr);
    const auto healthy = QString::fromStdString(doc->TransientDir.getStrValue());
    ASSERT_FALSE(healthy.isEmpty());
    EXPECT_TRUE(QFile::exists(healthy));
    app.closeDocument(name.c_str());
    EXPECT_FALSE(QFile::exists(healthy));
}

TEST_F(ApplicationTest, newDocumentObserversSeeInitializedLabel)
{
    auto& app = App::GetApplication();
    const auto name = app.getUniqueDocumentName("initializedDocumentLabel");
    std::string observedLabel;
    bool observed = false;
    auto connection = app.signalNewDocument.connect([&](const App::Document& document, bool) {
        if (name == document.getName()) {
            observed = true;
            observedLabel = document.Label.getStrValue();
        }
    });
    const auto cleanup = qScopeGuard([&] {
        connection.disconnect();
        if (app.getDocument(name.c_str())) {
            app.closeDocument(name.c_str());
        }
    });
    App::DocumentInitFlags flags;
    flags.createView = false;
    auto* document = app.newDocument(name.c_str(), "Ready for observers", flags);
    ASSERT_NE(document, nullptr);
    EXPECT_TRUE(observed);
    EXPECT_EQ(observedLabel, "Ready for observers");
    EXPECT_EQ(document->Label.getStrValue(), observedLabel);
    EXPECT_FALSE(document->hasPendingFileChanges());
}

TEST_F(ApplicationTest, newDocumentObserverLabelEditRemainsAuthoritative)
{
    auto& app = App::GetApplication();
    const auto name = app.getUniqueDocumentName("observerDocumentLabel");
    auto connection = app.signalNewDocument.connect([&](const App::Document& document, bool) {
        if (name == document.getName()) {
            const_cast<App::Document&>(document).Label.setValue("Observer label");
        }
    });
    const auto cleanup = qScopeGuard([&] {
        connection.disconnect();
        if (app.getDocument(name.c_str())) {
            app.closeDocument(name.c_str());
        }
    });
    App::DocumentInitFlags flags;
    flags.createView = false;
    auto* document = app.newDocument(name.c_str(), "Bootstrap label", flags);
    ASSERT_NE(document, nullptr);
    EXPECT_EQ(document->Label.getStrValue(), "Observer label");
    EXPECT_TRUE(document->hasPendingFileChanges());
}

namespace
{

int countNamedModule(const std::vector<std::string>& modules, const char* name)
{
    return static_cast<int>(std::count(modules.begin(), modules.end(), std::string(name)));
}

}  // namespace

TEST_F(ApplicationTest, importAndExportTypeListASinglePatternModuleOnce)
{
    App::GetApplication().addImportType("B8 single (*.b8singleonly)", "B8SingleModule");
    App::GetApplication().addExportType("B8 single (*.b8singleonly)", "B8SingleModule");

    EXPECT_EQ(
        countNamedModule(App::GetApplication().getImportModules("b8singleonly"), "B8SingleModule"),
        1);
    EXPECT_EQ(
        countNamedModule(App::GetApplication().getExportModules("b8singleonly"), "B8SingleModule"),
        1);

    App::GetApplication().addImportType("B8 a (*.b8twomod)", "B8ModA");
    App::GetApplication().addImportType("B8 b (*.b8twomod)", "B8ModB");
    const auto both = App::GetApplication().getImportModules("b8twomod");
    EXPECT_EQ(countNamedModule(both, "B8ModA"), 1);
    EXPECT_EQ(countNamedModule(both, "B8ModB"), 1);
}

TEST_F(ApplicationTest, importAndExportTypeListAModuleOnceWhenPatternsDifferOnlyByCase)
{
    App::GetApplication().addImportType(
        "B8 once (*.b8caseonce *.B8CASEONCE)", "B8OnceModule");
    App::GetApplication().addExportType(
        "B8 once (*.b8caseonce *.B8CASEONCE)", "B8OnceModule");

    EXPECT_EQ(
        countNamedModule(App::GetApplication().getImportModules("b8caseonce"), "B8OnceModule"),
        1);
    EXPECT_EQ(
        countNamedModule(App::GetApplication().getImportModules("B8CASEONCE"), "B8OnceModule"),
        1);
    EXPECT_EQ(
        countNamedModule(App::GetApplication().getExportModules("b8caseonce"), "B8OnceModule"),
        1);
    EXPECT_EQ(
        countNamedModule(App::GetApplication().getExportModules("B8CASEONCE"), "B8OnceModule"),
        1);
}

namespace
{

class ScopedScriptImports
{
public:
    explicit ScopedScriptImports(std::initializer_list<const char*> names)
        : previousPath(PySequence_List(PySys_GetObject("path")), true)
        , moduleNames(names)
    {}

    ~ScopedScriptImports()
    {
        EXPECT_EQ(PySys_SetObject("path", previousPath.ptr()), 0);
        for (const char* name : moduleNames) {
            if (PyDict_DelItemString(PyImport_GetModuleDict(), name) < 0) {
                PyErr_Clear();  // Failed imports are already removed by Python.
            }
        }
    }

private:
    Base::PyGILStateLocker lock;
    Py::Object previousPath;
    std::vector<const char*> moduleNames;
};

QString pythonStringLiteral(QString value)
{
    value.replace(QStringLiteral("\\"), QStringLiteral("\\\\"));
    value.replace(QStringLiteral("'"), QStringLiteral("\\'"));
    value.replace(QStringLiteral("\r"), QStringLiteral("\\r"));
    value.replace(QStringLiteral("\n"), QStringLiteral("\\n"));
    return QStringLiteral("'") + value + QStringLiteral("'");
}

std::string writeTempScript(const QTemporaryDir& dir, const QString& name, const QByteArray& content)
{
    QFile file(dir.filePath(name));
    EXPECT_TRUE(file.open(QIODevice::WriteOnly | QIODevice::Truncate));
    EXPECT_EQ(file.write(content), content.size());
    file.close();
    return QDir::fromNativeSeparators(file.fileName()).toStdString();
}

std::string readTempFile(const QString& path)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        return {};
    }
    return file.readAll().toStdString();
}

}  // namespace

TEST_F(ApplicationTest, processFilesConsoleModeThrowsAndStopsOnScriptFailure)
{
    QTemporaryDir tempDir;
    ASSERT_TRUE(tempDir.isValid());
    const ScopedScriptImports imports {"console_first_fail", "console_second_ok"};

    auto& cfg = App::Application::Config();
    const auto prevIt = cfg.find("RunMode");
    const bool hadRunMode = prevIt != cfg.end();
    const std::string prevRunMode = hadRunMode ? prevIt->second : std::string {};
    const auto cleanup = qScopeGuard([&] {
        if (hadRunMode) {
            cfg["RunMode"] = prevRunMode;
        }
        else {
            cfg.erase("RunMode");
        }
    });
    cfg["RunMode"] = "Exit";

    const QString logPath = pythonStringLiteral(
        QDir::fromNativeSeparators(tempDir.filePath(QStringLiteral("order's.txt"))));
    const std::string firstFail = writeTempScript(
        tempDir,
        QStringLiteral("console_first_fail.py"),
        QStringLiteral(
            "with open(%1, 'a', encoding='utf-8') as f:\n"
            "    f.write('first\\n')\n"
            "raise ValueError('console-boom')\n")
            .arg(logPath)
            .toUtf8());
    const std::string secondOk = writeTempScript(
        tempDir,
        QStringLiteral("console_second_ok.py"),
        QStringLiteral(
            "with open(%1, 'a', encoding='utf-8') as f:\n"
            "    f.write('second\\n')\n")
            .arg(logPath)
            .toUtf8());

    EXPECT_THROW(App::Application::processFiles({firstFail, secondOk}), Base::Exception);
    EXPECT_EQ(readTempFile(tempDir.filePath(QStringLiteral("order's.txt"))), "first\n");
}

TEST_F(ApplicationTest, processFilesGuiModeSwallowsExceptionAndContinuesWithoutRetryingScript)
{
    QTemporaryDir tempDir;
    ASSERT_TRUE(tempDir.isValid());
    const ScopedScriptImports imports {"gui_first_fail", "gui_second_ok"};

    auto& cfg = App::Application::Config();
    const auto prevIt = cfg.find("RunMode");
    const bool hadRunMode = prevIt != cfg.end();
    const std::string prevRunMode = hadRunMode ? prevIt->second : std::string {};
    const auto cleanup = qScopeGuard([&] {
        if (hadRunMode) {
            cfg["RunMode"] = prevRunMode;
        }
        else {
            cfg.erase("RunMode");
        }
    });
    cfg["RunMode"] = "Gui";

    const QString logPath = pythonStringLiteral(
        QDir::fromNativeSeparators(tempDir.filePath(QStringLiteral("order's.txt"))));
    const std::string firstFail = writeTempScript(
        tempDir,
        QStringLiteral("gui_first_fail.py"),
        QStringLiteral(
            "with open(%1, 'a', encoding='utf-8') as f:\n"
            "    f.write('first\\n')\n"
            "raise ValueError('gui-boom')\n")
            .arg(logPath)
            .toUtf8());
    const std::string secondOk = writeTempScript(
        tempDir,
        QStringLiteral("gui_second_ok.py"),
        QStringLiteral(
            "with open(%1, 'a', encoding='utf-8') as f:\n"
            "    f.write('second\\n')\n")
            .arg(logPath)
            .toUtf8());

    std::list<std::string> processed;
    EXPECT_NO_THROW(processed = App::Application::processFiles({firstFail, secondOk}));
    EXPECT_EQ(processed, std::list<std::string> {secondOk});
    EXPECT_EQ(readTempFile(tempDir.filePath(QStringLiteral("order's.txt"))), "first\nsecond\n");
}

TEST_F(ApplicationTest, processFilesLoadsExplicitPythonFileDespiteEarlierSameNameOnSysPath)
{
    QTemporaryDir earlierDir;
    QTemporaryDir targetDir;
    ASSERT_TRUE(earlierDir.isValid());
    ASSERT_TRUE(targetDir.isValid());
    const ScopedScriptImports imports {"startup_shadow_854", "startup_sibling_854"};

    Py::String pyEarlierDir(QDir::fromNativeSeparators(earlierDir.path()).toStdString());
    ASSERT_EQ(PyList_Insert(PySys_GetObject("path"), 0, pyEarlierDir.ptr()), 0);

    const QString logFile = targetDir.filePath(QStringLiteral("shadow.txt"));
    const QString logPath = pythonStringLiteral(QDir::fromNativeSeparators(logFile));
    writeTempScript(
        earlierDir,
        QStringLiteral("startup_shadow_854.py"),
        QStringLiteral(
            "SOURCE = 'earlier'\n"
            "with open(%1, 'a', encoding='utf-8') as f:\n"
            "    f.write('earlier\\n')\n")
            .arg(logPath)
            .toUtf8());
    writeTempScript(
        targetDir,
        QStringLiteral("startup_sibling_854.py"),
        QByteArray("VALUE = 854\n"));
    const std::string targetScript = writeTempScript(
        targetDir,
        QStringLiteral("startup_shadow_854.py"),
        QStringLiteral(
            "import startup_sibling_854\n"
            "SOURCE = 'target'\n"
            "with open(%1, 'a', encoding='utf-8') as f:\n"
            "    f.write(f'target:{startup_sibling_854.VALUE}\\n')\n")
            .arg(logPath)
            .toUtf8());

    EXPECT_EQ(
        App::Application::processFiles({targetScript}),
        std::list<std::string> {targetScript});
    EXPECT_EQ(readTempFile(logFile), "target:854\n");

    PyObject* loaded = PyDict_GetItemString(PyImport_GetModuleDict(), "startup_shadow_854");
    ASSERT_NE(loaded, nullptr);
    Py::Object source(PyObject_GetAttrString(loaded, "SOURCE"), true);
    EXPECT_EQ(Py::String(source).as_std_string("utf-8"), "target");
    Py::Object loadedFile(PyObject_GetAttrString(loaded, "__file__"), true);
    EXPECT_EQ(
        std::filesystem::canonical(Py::String(loadedFile).as_std_string("utf-8")),
        std::filesystem::canonical(targetScript));

    // Processing the exact same file again retains normal Python import caching.
    EXPECT_EQ(
        App::Application::processFiles({targetScript}),
        std::list<std::string> {targetScript});
    EXPECT_EQ(readTempFile(logFile), "target:854\n");
}

TEST_F(ApplicationTest, processFilesExecutesExplicitPythonFileWhenSameNameAlreadyLoaded)
{
    QTemporaryDir earlierDir;
    QTemporaryDir targetDir;
    ASSERT_TRUE(earlierDir.isValid());
    ASSERT_TRUE(targetDir.isValid());
    const ScopedScriptImports imports {"startup_loaded_854", "startup_nofile_854"};

    const QString logFile = targetDir.filePath(QStringLiteral("loaded.txt"));
    const QString logPath = pythonStringLiteral(QDir::fromNativeSeparators(logFile));

    const std::string earlierScript = writeTempScript(
        earlierDir,
        QStringLiteral("startup_loaded_854.py"),
        QByteArray("SOURCE = 'earlier'\n"));
    ASSERT_EQ(
        App::Application::processFiles({earlierScript}),
        std::list<std::string> {earlierScript});

    Py::Object noFileModule(PyModule_New("startup_nofile_854"), true);
    ASSERT_FALSE(noFileModule.isNull());
    ASSERT_EQ(PyObject_SetAttrString(noFileModule.ptr(), "__file__", Py_None), 0);
    ASSERT_EQ(PyDict_SetItemString(PyImport_GetModuleDict(), "startup_nofile_854", noFileModule.ptr()), 0);

    PyObject* originalSys = PyDict_GetItemString(PyImport_GetModuleDict(), "sys");
    ASSERT_NE(originalSys, nullptr);

    const std::string targetLoaded = writeTempScript(
        targetDir,
        QStringLiteral("startup_loaded_854.py"),
        QStringLiteral(
            "with open(%1, 'a', encoding='utf-8') as f:\n"
            "    f.write('target-file\\n')\n")
            .arg(logPath)
            .toUtf8());
    const std::string targetSys = writeTempScript(
        targetDir,
        QStringLiteral("sys.py"),
        QStringLiteral(
            "import sys\n"
            "assert sys.modules['sys'] is sys\n"
            "with open(%1, 'a', encoding='utf-8') as f:\n"
            "    f.write('builtin-ok\\n')\n")
            .arg(logPath)
            .toUtf8());
    const std::string targetNoFile = writeTempScript(
        targetDir,
        QStringLiteral("startup_nofile_854.py"),
        QStringLiteral(
            "with open(%1, 'a', encoding='utf-8') as f:\n"
            "    f.write('nofile-ok\\n')\n")
            .arg(logPath)
            .toUtf8());

    EXPECT_EQ(
        App::Application::processFiles({targetLoaded, targetSys, targetNoFile}),
        (std::list<std::string> {targetLoaded, targetSys, targetNoFile}));
    EXPECT_EQ(readTempFile(logFile), "target-file\nbuiltin-ok\nnofile-ok\n");

    PyObject* cachedLoaded = PyDict_GetItemString(PyImport_GetModuleDict(), "startup_loaded_854");
    ASSERT_NE(cachedLoaded, nullptr);
    Py::Object source(PyObject_GetAttrString(cachedLoaded, "SOURCE"), true);
    EXPECT_EQ(Py::String(source).as_std_string("utf-8"), "earlier");
    EXPECT_EQ(PyDict_GetItemString(PyImport_GetModuleDict(), "sys"), originalSys);
    EXPECT_EQ(PyDict_GetItemString(PyImport_GetModuleDict(), "startup_nofile_854"), noFileModule.ptr());
}

TEST_F(ApplicationTest, processFilesExplicitPythonFailureAndFallbackIgnoreShadowedSysPath)
{
    QTemporaryDir earlierDir;
    QTemporaryDir targetDir;
    ASSERT_TRUE(earlierDir.isValid());
    ASSERT_TRUE(targetDir.isValid());
    const ScopedScriptImports imports {
        "startup_fail_854",
        "startup_exit_854",
        "startup_missing_854",
        "startup_upper_854"};

    auto& cfg = App::Application::Config();
    const auto prevIt = cfg.find("RunMode");
    const bool hadRunMode = prevIt != cfg.end();
    const std::string prevRunMode = hadRunMode ? prevIt->second : std::string {};
    const auto cleanup = qScopeGuard([&] {
        if (hadRunMode) {
            cfg["RunMode"] = prevRunMode;
        }
        else {
            cfg.erase("RunMode");
        }
    });
    cfg["RunMode"] = "Exit";

    Py::String pyEarlierDir(QDir::fromNativeSeparators(earlierDir.path()).toStdString());
    ASSERT_EQ(PyList_Insert(PySys_GetObject("path"), 0, pyEarlierDir.ptr()), 0);

    const QString logFile = targetDir.filePath(QStringLiteral("fallback.txt"));
    const QString logPath = pythonStringLiteral(QDir::fromNativeSeparators(logFile));

    for (const auto* stem : {"startup_fail_854", "startup_exit_854", "startup_missing_854", "startup_upper_854"}) {
        writeTempScript(
            earlierDir,
            QString::fromLatin1(stem) + QStringLiteral(".py"),
            QStringLiteral(
                "with open(%1, 'a', encoding='utf-8') as f:\n"
                "    f.write('wrong-%2\\n')\n")
                .arg(logPath, QString::fromLatin1(stem))
                .toUtf8());
    }

    const std::string targetFail = writeTempScript(
        targetDir,
        QStringLiteral("startup_fail_854.py"),
        QByteArray("raise RuntimeError('explicit-fail-854')\n"));
    const std::string targetExit = writeTempScript(
        targetDir,
        QStringLiteral("startup_exit_854.py"),
        QByteArray("raise SystemExit(7)\n"));
    const std::string targetMissing = QDir::fromNativeSeparators(
        targetDir.filePath(QStringLiteral("startup_missing_854.py"))).toStdString();
    const std::string targetUpper = writeTempScript(
        targetDir,
        QStringLiteral("startup_upper_854.PY"),
        QStringLiteral(
            "with open(%1, 'a', encoding='utf-8') as f:\n"
            "    f.write('upper-ok\\n')\n")
            .arg(logPath)
            .toUtf8());

    EXPECT_THROW(App::Application::processFiles({targetFail}), Base::PyException);
    EXPECT_EQ(PyDict_GetItemString(PyImport_GetModuleDict(), "startup_fail_854"), nullptr);

    try {
        App::Application::processFiles({targetExit});
        FAIL() << "Expected SystemExitException";
    }
    catch (const Base::SystemExitException& e) {
        EXPECT_EQ(e.getExitCode(), 7);
    }
    EXPECT_EQ(PyDict_GetItemString(PyImport_GetModuleDict(), "startup_exit_854"), nullptr);

    EXPECT_THROW(App::Application::processFiles({targetMissing}), Base::Exception);
    EXPECT_EQ(PyDict_GetItemString(PyImport_GetModuleDict(), "startup_missing_854"), nullptr);

    EXPECT_EQ(
        App::Application::processFiles({targetUpper}),
        std::list<std::string> {targetUpper});
    EXPECT_EQ(readTempFile(logFile), "upper-ok\n");
}

TEST(ApplicationCommandLineTest, DirectLaunchLoadsExplicitPythonFileDespiteEarlierSysPath)
{
    QTemporaryDir directory;
    ASSERT_TRUE(directory.isValid());
    ASSERT_TRUE(QDir(directory.path()).mkdir(QStringLiteral("earlier")));
    ASSERT_TRUE(QDir(directory.path()).mkdir(QStringLiteral("target")));

    const QString earlierDir = directory.filePath(QStringLiteral("earlier"));
    const QString targetDir = directory.filePath(QStringLiteral("target"));
    const QString resultFile = directory.filePath(QStringLiteral("direct.txt"));
    const QString resultLit = pythonStringLiteral(QDir::fromNativeSeparators(resultFile));

    auto writeFile = [](const QString& path, const QByteArray& content) {
        QFile file(path);
        ASSERT_TRUE(file.open(QIODevice::WriteOnly | QIODevice::Truncate));
        ASSERT_EQ(file.write(content), content.size());
        file.close();
    };

    writeFile(
        QDir(earlierDir).filePath(QStringLiteral("startup_cli_854.py")),
        QStringLiteral(
            "with open(%1, 'w', encoding='utf-8') as f:\n"
            "    f.write('earlier')\n")
            .arg(resultLit)
            .toUtf8());
    const QString targetScript = QDir(targetDir).filePath(QStringLiteral("startup_cli_854.py"));
    writeFile(
        targetScript,
        QStringLiteral(
            "with open(%1, 'w', encoding='utf-8') as f:\n"
            "    f.write('target')\n")
            .arg(resultLit)
            .toUtf8());

    auto environment = QProcessEnvironment::systemEnvironment();
    for (const auto* name : {"FREECAD_USER_HOME", "FREECAD_USER_DATA", "FREECAD_USER_TEMP"}) {
        environment.insert(QString::fromLatin1(name), directory.path());
    }

    QProcess process;
    process.setWorkingDirectory(directory.path());
    process.setProcessEnvironment(environment);
    process.start(
        QString::fromUtf8(FREECAD_CMD_PATH),
        QStringList {QStringLiteral("--python-path"), earlierDir, targetScript});
    ASSERT_TRUE(process.waitForStarted());
    process.closeWriteChannel();
    ASSERT_TRUE(process.waitForFinished(30000));

    const auto output = process.readAllStandardOutput();
    const auto errors = process.readAllStandardError();
    EXPECT_EQ(process.exitStatus(), QProcess::NormalExit);
    EXPECT_EQ(process.exitCode(), 0) << output.toStdString() << "\n" << errors.toStdString();
    EXPECT_EQ(readTempFile(resultFile), "target");
}

TEST(ApplicationCommandLineTest, PassKeepsScriptArgumentsOutOfInputFiles)
{
    QTemporaryDir directory;
    ASSERT_TRUE(directory.isValid());
    writeTempScript(
        directory,
        QStringLiteral("script.py"),
        "import sys\n"
        "with open('argv.txt', 'w', encoding='utf-8') as out:\n"
        "    out.write('yes' if 'other.py' in sys.argv else 'no')\n"
    );
    writeTempScript(
        directory,
        QStringLiteral("other.py"),
        "with open('other-ran.txt', 'w', encoding='utf-8') as out:\n"
        "    out.write('ran')\n"
    );

    auto environment = QProcessEnvironment::systemEnvironment();
    for (const auto* name : {"FREECAD_USER_HOME", "FREECAD_USER_DATA", "FREECAD_USER_TEMP"}) {
        environment.insert(QString::fromLatin1(name), directory.path());
    }
    auto run = [&](const QStringList& arguments) {
        QProcess process;
        process.setWorkingDirectory(directory.path());
        process.setProcessEnvironment(environment);
        process.start(QString::fromUtf8(FREECAD_CMD_PATH), arguments);
        ASSERT_TRUE(process.waitForStarted());
        process.closeWriteChannel();
        ASSERT_TRUE(process.waitForFinished(
            static_cast<int>(tests::scaledTimeout(std::chrono::seconds(30)).count())));
        EXPECT_EQ(process.exitStatus(), QProcess::NormalExit);
        EXPECT_EQ(process.exitCode(), 0) << process.readAllStandardError().toStdString();
    };

    const QString marker = directory.filePath(QStringLiteral("other-ran.txt"));
    const QString argv = directory.filePath(QStringLiteral("argv.txt"));
    ASSERT_NO_FATAL_FAILURE(run({QStringLiteral("script.py"), QStringLiteral("other.py")}));
    EXPECT_EQ(readTempFile(marker), "ran");
    ASSERT_TRUE(QFile::remove(argv));
    ASSERT_TRUE(QFile::remove(marker));
    ASSERT_NO_FATAL_FAILURE(run({
        QStringLiteral("script.py"), QStringLiteral("--pass"), QStringLiteral("other.py")
    }));
    EXPECT_EQ(readTempFile(argv), "yes");
    EXPECT_FALSE(QFile::exists(marker));
}

TEST_F(ApplicationTest, processCmdLineFilesRunsCodeTooLongForAFileName)
{
    auto& config = App::Application::Config();
    const auto savedConfig = config;
    config["RunMode"] = "Cmd";
    config["OpenFileCount"] = "1";
    config["OpenFile0"] = "# " + std::string(300, 'x') + "\nprint('reached')";

    App::Application::processCmdLineFiles();
    const std::string runMode = config["RunMode"];
    config = savedConfig;

    EXPECT_EQ(runMode, "Exit");
}

TEST_F(ApplicationTest, HyphenatedDocumentNameLookupActivateAndClose)
{
    auto& app = App::GetApplication();
    App::DocumentInitFlags flags;
    flags.createView = false;

    std::vector<std::string> createdNames;
    const auto cleanup = qScopeGuard([&] {
        for (const auto& name : createdNames) {
            if (app.getDocument(name.c_str())) {
                app.closeDocument(name.c_str());
            }
        }
    });

    auto* doc = app.newDocument("some-thing", nullptr, flags);
    ASSERT_NE(doc, nullptr);
    const std::string sanitizedName = doc->getName();
    createdNames.push_back(sanitizedName);
    EXPECT_EQ(sanitizedName, "some_thing");

    EXPECT_EQ(app.getDocument("some_thing"), doc);
    EXPECT_EQ(app.getDocument("some-thing"), doc);
    EXPECT_EQ(app.getDocumentOrActive("some-thing"), doc);

    {
        const auto handle = App::Internal::DocumentLifetimeHandle::lookup(app, "some-thing");
        EXPECT_TRUE(handle);
        if (handle) {
            EXPECT_EQ(handle->name(), "some_thing");
            const auto admission = handle->admit();
            EXPECT_TRUE(admission);
            if (admission) {
                EXPECT_EQ(admission->document(), doc);
            }
        }
    }

    app.setActiveDocument("");
    EXPECT_EQ(app.getActiveDocument(), nullptr);
    EXPECT_NO_THROW(app.setActiveDocument("some-thing"));
    EXPECT_EQ(app.getActiveDocument(), doc);

    EXPECT_NO_THROW(
        Base::Interpreter().runString(
            "import FreeCAD\n"
            "assert FreeCAD.getDocument('some-thing').Name == 'some_thing'\n"
        )
    );
    EXPECT_NO_THROW(
        Base::Interpreter().runString(
            "import FreeCAD\n"
            "FreeCAD.setActiveDocument('')\n"
            "assert FreeCAD.ActiveDocument is None\n"
            "FreeCAD.setActiveDocument('some-thing')\n"
            "assert FreeCAD.ActiveDocument.Name == 'some_thing'\n"
        )
    );
    EXPECT_NO_THROW(
        Base::Interpreter().runString(
            "import FreeCAD\n"
            "FreeCAD.closeDocument('some-thing')\n"
        )
    );
    EXPECT_EQ(app.getDocument("some_thing"), nullptr);
    EXPECT_EQ(app.getDocument("some-thing"), nullptr);

    if (!app.getDocument("some_thing")) {
        EXPECT_NO_THROW(
            Base::Interpreter().runString(
                "import FreeCAD\n"
                "for fn in (FreeCAD.getDocument, FreeCAD.closeDocument):\n"
                "    try:\n"
                "        fn('some-thing')\n"
                "    except NameError:\n"
                "        pass\n"
                "    else:\n"
                "        raise AssertionError('Expected NameError for closed document')\n"
            )
        );
    }

    auto* other = app.newDocument("other-doc", nullptr, flags);
    ASSERT_NE(other, nullptr);
    createdNames.emplace_back(other->getName());
    EXPECT_STREQ(other->getName(), "other_doc");
    EXPECT_TRUE(app.closeDocument("other-doc"));
    EXPECT_EQ(app.getDocument("other_doc"), nullptr);
    EXPECT_EQ(app.getDocument("other-doc"), nullptr);

    auto* digitDoc = app.newDocument("123-doc", nullptr, flags);
    ASSERT_NE(digitDoc, nullptr);
    createdNames.emplace_back(digitDoc->getName());
    EXPECT_STREQ(digitDoc->getName(), "_123_doc");
    EXPECT_EQ(app.getDocument("123-doc"), digitDoc);
    EXPECT_TRUE(app.closeDocument("123-doc"));
    EXPECT_EQ(app.getDocument("_123_doc"), nullptr);
}

TEST_F(ApplicationTest, DocumentNameLookupRejectsEmptyNullAndMissingNames)
{
    auto& app = App::GetApplication();
    App::DocumentInitFlags flags;
    flags.createView = false;

    auto* underscoreDoc = app.newDocument("-", nullptr, flags);
    ASSERT_NE(underscoreDoc, nullptr);
    const std::string sanitizedName = underscoreDoc->getName();
    const auto cleanup = qScopeGuard([&] {
        if (app.getDocument(sanitizedName.c_str())) {
            app.closeDocument(sanitizedName.c_str());
        }
    });
    EXPECT_EQ(sanitizedName, "_");
    EXPECT_EQ(app.getDocument("_"), underscoreDoc);
    ASSERT_EQ(app.getDocument("-"), underscoreDoc);

    // Base::Tools::getIdentifier("") is "_", so empty/null names must never fall back to "_".
    EXPECT_EQ(app.getDocument(nullptr), nullptr);
    EXPECT_EQ(app.getDocument(""), nullptr);
    EXPECT_FALSE(App::Internal::DocumentLifetimeHandle::lookup(app, ""));
    EXPECT_FALSE(app.closeDocument(static_cast<const char*>(nullptr)));
    EXPECT_FALSE(app.closeDocument(""));
    EXPECT_EQ(app.getDocument("_"), underscoreDoc);

    EXPECT_NO_THROW(
        Base::Interpreter().runString(
            "import FreeCAD\n"
            "for fn in (FreeCAD.getDocument, FreeCAD.closeDocument):\n"
            "    try:\n"
            "        fn('')\n"
            "    except NameError:\n"
            "        pass\n"
            "    else:\n"
            "        raise AssertionError('Expected NameError for empty document name')\n"
        )
    );

    EXPECT_EQ(app.getDocument("missing_doc_1380"), nullptr);
    EXPECT_EQ(app.getDocument("missing-doc-1380"), nullptr);
    EXPECT_FALSE(App::Internal::DocumentLifetimeHandle::lookup(app, "missing_doc_1380"));
    EXPECT_FALSE(App::Internal::DocumentLifetimeHandle::lookup(app, "missing-doc-1380"));
    EXPECT_FALSE(app.closeDocument("missing_doc_1380"));
    EXPECT_FALSE(app.closeDocument("missing-doc-1380"));

    EXPECT_TRUE(app.closeDocument("-"));
    EXPECT_EQ(app.getDocument("_"), nullptr);
}

// SPDX-License-Identifier: LGPL-2.1-or-later

#include <gtest/gtest.h>
#include <gtest/gtest-spi.h>

#include <QApplication>
#include <QCoreApplication>
#include <QDir>
#include <QEventLoop>
#include <QFile>
#include <QFileInfo>
#include <QMetaObject>
#include <QProcess>
#include <QProcessEnvironment>
#include <QTemporaryDir>
#include <QScopeGuard>

#include <Inventor/SoRenderManager.h>
#include <Inventor/nodes/SoCamera.h>
#include <Inventor/sensors/SoNodeSensor.h>

#include <App/Application.h>
#include <App/Document.h>
#include <App/DocumentCommandHandle.h>
#include <App/DocumentCollaborationService.h>
#include <App/DocumentExecutionLane.h>
#include <App/DocumentObject.h>
#include <App/MainThreadSignal.h>
#include <App/RecoverySnapshot.h>
#include <Base/Exception.h>
#include <Base/Interpreter.h>
#include <Base/Sequencer.h>
#include <App/MutationClassification.h>
#include <Gui/DocumentExecutionIngress.h>
#include <Gui/Application.h>
#include <Gui/AutoSaver.h>
#include <Gui/RecoveryWriteExecutor.h>
#include <QTimer>
#include <Gui/Document.h>
#include <Gui/DocumentRecovery.h>
#include <Gui/DocumentRecoveryInternal.h>
#include <Gui/MainWindow.h>
#include <Gui/View3DInventor.h>
#include <Gui/View3DInventorViewer.h>
#include "CollaborationGuiTestHelpers.h"
#include <src/TimeScale.h>
#include "DocumentExecutionWaitTestHelpers.h"
#include <src/App/InitApplication.h>

#include <zipios++/zipfile.h>
#include <zipios++/zipoutputstream.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <future>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#ifdef __linux__
# include <filesystem>
#endif

using Gui::Dialog::DocumentRecoveryInternal::ProjectValidationResult;
using Gui::Dialog::DocumentRecoveryInternal::checkXmlFiles;
using Gui::Dialog::DocumentRecoveryInternal::checkZipData;
using Gui::Dialog::DocumentRecoveryInternal::parseRecoveryCollaborationProvenance;
using Gui::Dialog::DocumentRecoveryInternal::validateProjectArchive;

namespace
{

constexpr const char* kMinimalDocumentXml =
    "<?xml version='1.0' encoding='utf-8'?>\n"
    "<Document SchemaVersion=\"4\">\n"
    "</Document>\n";

constexpr const char* kMinimalGuiDocumentXml =
    "<?xml version='1.0' encoding='utf-8'?>\n"
    "<GuiDocument SchemaVersion=\"1\">\n"
    "</GuiDocument>\n";

constexpr const char* kMalformedXml = "<?xml version='1.0'?><Document>";

constexpr const char* kForceRecoveryCloseRaise = "FREECAD_FORCE_RECOVERY_CLOSE_RAISE";

QString writeFcstdLikeZipAt(const QString& directoryPath, const QString& name,
                            int extraBinaryEntries, bool includeGuiDocument,
                            const char* documentXml, const char* guiXml = nullptr)
{
    const QString path = QDir(directoryPath).filePath(name);
    {
        zipios::ZipOutputStream zos(path.toStdString());
        zos.putNextEntry("Document.xml");
        zos << documentXml;
        zos.closeEntry();

        if (includeGuiDocument) {
            zos.putNextEntry("GuiDocument.xml");
            zos << (guiXml ? guiXml : kMinimalGuiDocumentXml);
            zos.closeEntry();
        }

        for (int i = 0; i < extraBinaryEntries; ++i) {
            const std::string entry = "Extra/Data" + std::to_string(i) + ".bin";
            zos.putNextEntry(entry);
            zos << "payload-" << i;
            zos.closeEntry();
        }
        zos.close();
    }
    return path;
}

QString writeFcstdLikeZip(const QTemporaryDir& dir, const QString& name,
                          int extraBinaryEntries, bool includeGuiDocument,
                          const char* documentXml, const char* guiXml = nullptr)
{
    return writeFcstdLikeZipAt(dir.path(), name, extraBinaryEntries, includeGuiDocument,
                               documentXml, guiXml);
}

bool writeProjectWithoutGuiDocument(const QString& sourcePath, const QString& targetPath)
{
    zipios::ZipFile input(sourcePath.toStdString());
    zipios::ZipOutputStream output(targetPath.toStdString());
    bool keptDocument = false;
    for (const auto& entry : input.entries()) {
        const std::string entryName = entry->getName();
        if (entryName == "GuiDocument.xml") {
            continue;
        }
        if (entryName == "Document.xml") {
            keptDocument = true;
        }
        std::unique_ptr<std::istream> stream(input.getInputStream(entry));
        std::ostringstream buffer;
        buffer << stream->rdbuf();
        const std::string data = buffer.str();
        output.putNextEntry(entryName);
        output.write(data.data(), static_cast<std::streamsize>(data.size()));
        output.closeEntry();
    }
    output.close();
    return keptDocument;
}

void initializeRecoveryGui()
{
    if (qgetenv("QT_QPA_PLATFORM").isEmpty()) {
        qputenv("QT_QPA_PLATFORM", "offscreen");
    }

    static int argc = 1;
    static char executable[] = "Gui_tests_run";
    static char* argv[] = {executable, nullptr};
    if (!QApplication::instance()) {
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

std::string metadataXmlWithProvenance(std::string_view provenanceXml)
{
    std::string xml =
        "<?xml version='1.0' encoding='utf-8'?>\n"
        "<AutoRecovery SchemaVersion=\"1\">\n"
        "  <Status>Created</Status>\n"
        "  <Label>Recovered</Label>\n"
        "  <FileName></FileName>\n";
    xml.append(provenanceXml);
    xml.append("\n</AutoRecovery>\n");
    return xml;
}

bool processEventsUntil(const std::function<bool()>& predicate)
{
    const auto deadline = std::chrono::steady_clock::now() + tests::scaledTimeout(std::chrono::seconds(30));
    while (std::chrono::steady_clock::now() < deadline) {
        QCoreApplication::sendPostedEvents(nullptr, 0);
        QCoreApplication::processEvents(QEventLoop::AllEvents);
        if (predicate()) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return predicate();
}

class RecoveryGuiTest: public ::testing::Test
{
protected:
    static void SetUpTestSuite()
    {
        initializeRecoveryGui();
    }
};

class AutoSaverRecoveryTest: public RecoveryGuiTest
{
protected:
    enum class ClosePath { GuiAsync, WorkerAsync, Direct };
    void verifyCloseBeforeCompletionPoll(ClosePath path);

    static void SetUpTestSuite()
    {
        RecoveryGuiTest::SetUpTestSuite();
        Gui::AutoSaver::instance()->setTimeout(3600000);
        Gui::AutoSaver::instance()->setCompressed(true);
    }

    static void TearDownTestSuite()
    {
        Gui::AutoSaver::instance()->setTimeout(900000);
    }

    void SetUp() override
    {
        App::DocumentInitFlags flags;
        flags.createView = false;
        documentName = App::GetApplication().getUniqueDocumentName("guiRecoveryAutosave");
        document = App::GetApplication().newDocument(
            documentName.c_str(), "gui recovery autosave", flags);
        ASSERT_NE(document, nullptr);
        guiDocument = Gui::Application::Instance->getDocument(document);
        ASSERT_NE(guiDocument, nullptr);
        object = document->addObject("App::FeatureTest", "AutosaveTarget");
        ASSERT_NE(object, nullptr);
        Gui::Test::recomputeWithoutBlockingGui(*document);
        ASSERT_TRUE(document->canWriteRecoverySnapshot());
        removeRecoveryOutputs();
    }

    void TearDown() override
    {
        cleanupDocument();
    }

    static bool waitForLaneCloseAdmission(
        const std::shared_ptr<App::DocumentExecutionLane>& lane)
    {
        if (!lane) {
            return true;
        }
        if (!processEventsUntil([&] {
                return lane->isIdle() || lane->isClosingOrShuttingDown();
            })) {
            return false;
        }
        if (lane->isClosingOrShuttingDown()) {
            return true;
        }
        // The lane reports idle while a cancelled recovery write or other owner
        // dispatch is still queued or unwinding, and GUI close is refused until
        // prior dispatches release. This FIFO barrier completes only afterwards.
        std::future<void> released;
        try {
            released = lane->postToOwner([] {});
        }
        catch (const App::DocumentWouldBlock&) {
            return lane->isClosingOrShuttingDown();
        }
        if (!processEventsUntil([&] {
                return lane->isClosingOrShuttingDown()
                    || released.wait_for(std::chrono::seconds(0)) == std::future_status::ready;
            })) {
            return false;
        }
        return processEventsUntil([&] {
            return lane->isClosingOrShuttingDown()
                || (lane->isIdle() && lane->permitsApplicationClose());
        });
    }

    static void closeRecoveryBlockerDocument(const std::string& name)
    {
        auto* live = App::GetApplication().getDocument(name.c_str());
        if (!live) {
            return;
        }
        if (auto* rawLane = live->executionLane()) {
            EXPECT_TRUE(waitForLaneCloseAdmission(rawLane->shared_from_this())) << name;
        }
        if (App::GetApplication().getDocument(name.c_str())) {
            EXPECT_TRUE(App::GetApplication().closeDocument(name.c_str())) << name;
            QCoreApplication::processEvents(QEventLoop::AllEvents);
        }
    }

    void cleanupDocument()
    {
        if (auto* current = App::GetApplication().getDocument(documentName.c_str())) {
            // A fatal assertion may leave an unpolled completion capturing
            // test-body locals. Drop it before pumping events in teardown or
            // in the next suite, then retire the writer before closing.
            Gui::AutoSaver::instance()->cancelRecoveryWrite(*current);
            if (auto* rawLane = current->executionLane()) {
                EXPECT_TRUE(waitForLaneCloseAdmission(rawLane->shared_from_this()))
                    << documentName;
            }
        }
        document = App::GetApplication().getDocument(documentName.c_str());
        if (document) {
            const QFileInfo metadataInfo(metadataPath());
            if (metadataInfo.isDir()) {
                QDir(metadataInfo.absoluteFilePath()).removeRecursively();
            }
            if (App::GetApplication().getDocument(documentName.c_str())) {
                EXPECT_TRUE(App::GetApplication().closeDocument(documentName.c_str()));
                QCoreApplication::processEvents(QEventLoop::AllEvents);
            }
        }
        document = nullptr;
        guiDocument = nullptr;
        object = nullptr;
    }

    QString archivePath() const
    {
        return QDir(QString::fromUtf8(document->TransientDir.getValue()))
            .filePath(QStringLiteral("fc_recovery_file.fcstd"));
    }

    QString metadataPath() const
    {
        return QDir(QString::fromUtf8(document->TransientDir.getValue()))
            .filePath(QStringLiteral("fc_recovery_file.xml"));
    }

    void removeRecoveryOutputs() const
    {
        QFile::remove(archivePath());
        QFile::remove(metadataPath());
    }

    void flush() const
    {
        Gui::Test::flushAutoSaverWithoutBlockingGui(*document);
    }

    // The lane owner thread publishes the archive first and its metadata last,
    // so wait for both rather than racing the metadata write.
    bool waitForRecoveryArchive() const
    {
        return processEventsUntil([this] {
            if (!QFileInfo(archivePath()).isFile() && document->canWriteRecoverySnapshot()) {
                Gui::Test::flushAutoSaverWithoutBlockingGui(*document);
            }
            return QFileInfo(archivePath()).isFile() && QFileInfo(metadataPath()).isFile();
        });
    }

    App::Document* document {nullptr};
    Gui::Document* guiDocument {nullptr};
    App::DocumentObject* object {nullptr};
    std::string documentName;
};

#ifdef __linux__
int countOpenFds()
{
    namespace fs = std::filesystem;
    int count = 0;
    std::error_code ec;
    for (fs::directory_iterator it(fs::path("/proc/self/fd"), ec), end; !ec && it != end;
         it.increment(ec)) {
        ++count;
    }
    return count;
}
#endif

}  // namespace

TEST(DocumentRecoveryProvenance, CopiesExactDecimalUint64Values)
{
    const auto xml = metadataXmlWithProvenance(
        "  <CollaborationProvenance SchemaVersion=\"1\">\n"
        "    <SourceDocumentInstanceId>18446744073709551615</SourceDocumentInstanceId>\n"
        "    <SourceLifecycleEpoch>9223372036854775808</SourceLifecycleEpoch>\n"
        "    <LatestPublicationSequence>9007199254740993</LatestPublicationSequence>\n"
        "  </CollaborationProvenance>"
    );

    const auto provenance = parseRecoveryCollaborationProvenance(xml);
    ASSERT_TRUE(provenance.has_value());
    EXPECT_EQ(provenance->schemaVersion, 1U);
    EXPECT_EQ(provenance->sourceDocumentInstanceId,
              std::numeric_limits<std::uint64_t>::max());
    EXPECT_EQ(provenance->sourceLifecycleEpoch, UINT64_C(9223372036854775808));
    EXPECT_EQ(provenance->latestPublicationSequence, UINT64_C(9007199254740993));
}

TEST(DocumentRecoveryProvenance, LegacyMetadataRemainsAcceptedWithoutProvenance)
{
    const auto xml = metadataXmlWithProvenance("");
    EXPECT_FALSE(parseRecoveryCollaborationProvenance(xml).has_value());
}

TEST(DocumentRecoveryProvenance, MalformedAndUnsupportedOptionalProvenanceAreIgnored)
{
    const std::vector<std::string_view> invalidProvenance {
        "  <CollaborationProvenance SchemaVersion=\"2\">\n"
        "    <SourceDocumentInstanceId>1</SourceDocumentInstanceId>\n"
        "    <SourceLifecycleEpoch>2</SourceLifecycleEpoch>\n"
        "    <LatestPublicationSequence>3</LatestPublicationSequence>\n"
        "  </CollaborationProvenance>",
        "  <CollaborationProvenance SchemaVersion=\"1\">\n"
        "    <SourceDocumentInstanceId>-1</SourceDocumentInstanceId>\n"
        "    <SourceLifecycleEpoch>2</SourceLifecycleEpoch>\n"
        "    <LatestPublicationSequence>3</LatestPublicationSequence>\n"
        "  </CollaborationProvenance>",
        "  <CollaborationProvenance SchemaVersion=\"1\">\n"
        "    <SourceDocumentInstanceId>18446744073709551616</SourceDocumentInstanceId>\n"
        "    <SourceLifecycleEpoch>2</SourceLifecycleEpoch>\n"
        "    <LatestPublicationSequence>3</LatestPublicationSequence>\n"
        "  </CollaborationProvenance>",
        "  <CollaborationProvenance SchemaVersion=\"1\">\n"
        "    <SourceDocumentInstanceId>1</SourceDocumentInstanceId>\n"
        "    <LatestPublicationSequence>3</LatestPublicationSequence>\n"
        "  </CollaborationProvenance>",
    };

    for (const auto provenance : invalidProvenance) {
        EXPECT_FALSE(parseRecoveryCollaborationProvenance(
                         metadataXmlWithProvenance(provenance))
                         .has_value())
            << provenance;
    }
}

TEST_F(RecoveryGuiTest, LegacyAndMalformedOptionalProvenanceRemainRecoverableEntries)
{
    const std::vector<std::string> metadataDocuments {
        metadataXmlWithProvenance(""),
        metadataXmlWithProvenance(
            "  <CollaborationProvenance SchemaVersion=\"1\">\n"
            "    <SourceDocumentInstanceId>not-a-number</SourceDocumentInstanceId>\n"
            "    <SourceLifecycleEpoch>2</SourceLifecycleEpoch>\n"
            "    <LatestPublicationSequence>3</LatestPublicationSequence>\n"
            "  </CollaborationProvenance>"
        ),
    };

    for (const auto& metadata : metadataDocuments) {
        QTemporaryDir temporary;
        ASSERT_TRUE(temporary.isValid());
        const QString recoveryDir = temporary.filePath(QStringLiteral("recovery"));
        ASSERT_TRUE(QDir().mkpath(recoveryDir));
        writeFcstdLikeZipAt(recoveryDir, QStringLiteral("fc_recovery_file.fcstd"), 0,
                            false, kMinimalDocumentXml);

        QFile metadataFile(QDir(recoveryDir).filePath(QStringLiteral("fc_recovery_file.xml")));
        ASSERT_TRUE(metadataFile.open(QIODevice::WriteOnly));
        ASSERT_EQ(metadataFile.write(metadata.data(), static_cast<qint64>(metadata.size())),
                  static_cast<qint64>(metadata.size()));
        metadataFile.close();

        Gui::Dialog::DocumentRecovery dialog({QFileInfo(recoveryDir)});
        EXPECT_TRUE(dialog.foundDocuments());
    }
}

TEST_F(RecoveryGuiTest, ReopenedDocumentKeepsProvenanceDiagnosticAndGetsFreshRuntimeIdentity)
{
    QTemporaryDir temporary;
    ASSERT_TRUE(temporary.isValid());
    const QString projectPath = temporary.filePath(QStringLiteral("source.FCStd"));

    App::DocumentInitFlags flags;
    flags.createView = false;
    const std::string sourceName =
        App::GetApplication().getUniqueDocumentName("recoveryIdentitySource");
    auto* source = App::GetApplication().newDocument(
        sourceName.c_str(), "recovery identity source", flags);
    ASSERT_NE(source, nullptr);
    ASSERT_NE(source->addObject("App::FeatureTest", "SourceObject"), nullptr);
    Gui::Test::recomputeWithoutBlockingGui(*source);
    Gui::Test::saveAsWithoutBlockingGui(*source, projectPath.toUtf8().constData());
    ASSERT_TRUE(QFileInfo::exists(projectPath));

    const auto sourceIdentity = source->collaborationIdentity();
    App::RecoverySnapshotMetadata metadata;
    metadata.sourceDocumentInstanceId = sourceIdentity.instanceId;
    metadata.sourceLifecycleEpoch = sourceIdentity.lifecycleEpoch;
    metadata.latestPublicationSequence = std::numeric_limits<std::uint64_t>::max();
    const std::string metadataXml = App::serializeRecoverySnapshotMetadata(
        "Recovered source", {}, metadata);

    const QString recoveryDir = temporary.filePath(QStringLiteral("recovery"));
    ASSERT_TRUE(QDir().mkpath(recoveryDir));
    const QString recoveryArchive =
        QDir(recoveryDir).filePath(QStringLiteral("fc_recovery_file.fcstd"));
    ASSERT_TRUE(QFile::copy(projectPath, recoveryArchive));
    QFile metadataFile(QDir(recoveryDir).filePath(QStringLiteral("fc_recovery_file.xml")));
    ASSERT_TRUE(metadataFile.open(QIODevice::WriteOnly));
    ASSERT_EQ(metadataFile.write(metadataXml.data(), static_cast<qint64>(metadataXml.size())),
              static_cast<qint64>(metadataXml.size()));
    metadataFile.close();

    App::GetApplication().closeDocument(sourceName.c_str());
    QCoreApplication::processEvents(QEventLoop::AllEvents);

    const auto parsed = parseRecoveryCollaborationProvenance(metadataXml);
    ASSERT_TRUE(parsed.has_value());
    ASSERT_EQ(parsed->sourceDocumentInstanceId, sourceIdentity.instanceId);
    ASSERT_EQ(parsed->sourceLifecycleEpoch, sourceIdentity.lifecycleEpoch);

    const auto documentsBeforeRecovery = App::GetApplication().getDocuments();
    Gui::Dialog::DocumentRecovery dialog({QFileInfo(recoveryDir)});
    ASSERT_TRUE(dialog.foundDocuments());
    dialog.accept();

    const auto documentsAfterRecovery = App::GetApplication().getDocuments();
    const auto recovered = std::find_if(
        documentsAfterRecovery.begin(), documentsAfterRecovery.end(),
        [&](const App::Document* candidate) {
            return std::find(documentsBeforeRecovery.begin(),
                             documentsBeforeRecovery.end(),
                             candidate)
                == documentsBeforeRecovery.end();
        });
    ASSERT_NE(recovered, documentsAfterRecovery.end());
    auto* reopened = *recovered;
    ASSERT_NE(reopened, nullptr);
    const auto reopenedIdentity = reopened->collaborationIdentity();
    EXPECT_NE(reopenedIdentity.instanceId, parsed->sourceDocumentInstanceId);
    EXPECT_NE(reopenedIdentity.lifecycleEpoch, parsed->sourceLifecycleEpoch);

    const auto revisions = reopened->collaborationRevisions().pollPublications(
        {reopenedIdentity.instanceId, reopenedIdentity.lifecycleEpoch, 0}, 0);
    EXPECT_NE(revisions.latestSequence, parsed->latestPublicationSequence)
        << "recovery provenance must not restore the old publication stream";

    App::GetApplication().closeDocument(reopened->getName());
    QCoreApplication::processEvents(QEventLoop::AllEvents);
}

TEST_F(RecoveryGuiTest, StatusRewritePreservesExactCollaborationProvenance)
{
    QTemporaryDir temporary;
    ASSERT_TRUE(temporary.isValid());
    const QString recoveryDir = temporary.filePath(QStringLiteral("recovery"));
    ASSERT_TRUE(QDir().mkpath(recoveryDir));
    writeFcstdLikeZipAt(recoveryDir, QStringLiteral("fc_recovery_file.fcstd"), 0,
                        false, kMinimalDocumentXml);

    const QString corruptOriginal = temporary.filePath(QStringLiteral("corrupt.FCStd"));
    QFile original(corruptOriginal);
    ASSERT_TRUE(original.open(QIODevice::WriteOnly));
    ASSERT_GT(original.write("not a project"), 0);
    original.close();

    const App::RecoverySnapshotMetadata expected {
        App::RecoverySnapshotMetadata::CurrentSchemaVersion,
        std::numeric_limits<std::uint64_t>::max(),
        UINT64_C(9223372036854775808),
        UINT64_C(9007199254740993),
    };
    const auto metadataXml = App::serializeRecoverySnapshotMetadata(
        "Recovered", corruptOriginal.toStdString(), expected);
    const QString metadataPath =
        QDir(recoveryDir).filePath(QStringLiteral("fc_recovery_file.xml"));
    QFile metadataFile(metadataPath);
    ASSERT_TRUE(metadataFile.open(QIODevice::WriteOnly));
    ASSERT_EQ(metadataFile.write(metadataXml.data(), static_cast<qint64>(metadataXml.size())),
              static_cast<qint64>(metadataXml.size()));
    metadataFile.close();

    Gui::Dialog::DocumentRecovery dialog({QFileInfo(recoveryDir)});
    ASSERT_TRUE(dialog.foundDocuments());

    ASSERT_TRUE(metadataFile.open(QIODevice::ReadOnly));
    const QByteArray rewritten = metadataFile.readAll();
    metadataFile.close();
    EXPECT_TRUE(rewritten.contains("<Status>Corrupted</Status>"));
    const auto parsed = parseRecoveryCollaborationProvenance(
        std::string_view(rewritten.constData(), static_cast<std::size_t>(rewritten.size())));
    ASSERT_TRUE(parsed.has_value());
    EXPECT_EQ(*parsed, expected);
}

TEST_F(AutoSaverRecoveryTest, OrdinaryChangesWaitForConfiguredTimer)
{
    object->Label.setValue("ordinary dirty work");
    Gui::Test::recomputeWithoutBlockingGui(*document);
    ASSERT_TRUE(document->canWriteRecoverySnapshot());
    QCoreApplication::processEvents(QEventLoop::AllEvents);

    EXPECT_FALSE(QFileInfo::exists(archivePath()));
    EXPECT_FALSE(QFileInfo::exists(metadataPath()));

    flush();
    EXPECT_TRUE(QFileInfo(archivePath()).isFile());
    EXPECT_TRUE(QFileInfo(metadataPath()).isFile());
}

TEST_F(AutoSaverRecoveryTest, LaterMutationInSameCategorySchedulesAnotherSnapshot)
{
    object->Label.setValue("first model mutation");
    Gui::Test::recomputeWithoutBlockingGui(*document);
    flush();
    ASSERT_TRUE(QFileInfo(archivePath()).isFile());
    ASSERT_TRUE(QFileInfo(metadataPath()).isFile());

    removeRecoveryOutputs();
    object->Label.setValue("second model mutation");
    Gui::Test::recomputeWithoutBlockingGui(*document);
    flush();

    EXPECT_TRUE(QFileInfo(archivePath()).isFile())
        << "Model-to-Model mutations must re-arm auto-recovery after a successful snapshot";
    EXPECT_TRUE(QFileInfo(metadataPath()).isFile());
}

TEST_F(AutoSaverRecoveryTest, RecoveryOutcomeDoesNotAdvanceCanonicalSavepoint)
{
    std::optional<App::DocumentSaveOutcome> recoveryOutcome;
    auto connection = document->signalSaveOutcome().connect(
        [&](const App::Document&, const App::DocumentSaveOutcome& outcome) {
            if (outcome.intent == App::DocumentSaveIntent::Recovery) {
                recoveryOutcome = outcome;
            }
        });

    object->Label.setValue("recovery outcome source");
    Gui::Test::recomputeWithoutBlockingGui(*document);
    flush();
    connection.disconnect();

    ASSERT_TRUE(recoveryOutcome.has_value());
    EXPECT_EQ(recoveryOutcome->disposition, App::DocumentSaveDisposition::CopyWritten);
    EXPECT_TRUE(recoveryOutcome->fileWritten);
    EXPECT_TRUE(document->hasPendingFileChanges());
    EXPECT_FALSE(document->lastCanonicalSaveFailed());
}

TEST_F(AutoSaverRecoveryTest, AppTransactionDefersAndRetriesAfterStableSignal)
{
    document->openTransaction("defer recovery write");
    object->Label.setValue("inside app transaction");
    ASSERT_FALSE(document->canWriteRecoverySnapshot());

    flush();
    EXPECT_FALSE(QFileInfo::exists(archivePath()));
    EXPECT_FALSE(QFileInfo::exists(metadataPath()));

    document->commitTransaction();
    Gui::Test::recomputeWithoutBlockingGui(*document);
    ASSERT_TRUE(document->canWriteRecoverySnapshot());
    EXPECT_TRUE(waitForRecoveryArchive());
    EXPECT_TRUE(QFileInfo(metadataPath()).isFile());
}

TEST_F(AutoSaverRecoveryTest, PendingRecomputeDefersAndRetriesAfterRecompute)
{
    object->touch();
    ASSERT_TRUE(document->mustExecute());

    flush();
    EXPECT_FALSE(QFileInfo::exists(archivePath()));
    EXPECT_FALSE(QFileInfo::exists(metadataPath()));

    Gui::Test::recomputeWithoutBlockingGui(*document);
    ASSERT_TRUE(document->canWriteRecoverySnapshot());
    EXPECT_TRUE(waitForRecoveryArchive());
    EXPECT_TRUE(QFileInfo(metadataPath()).isFile());
}

TEST_F(AutoSaverRecoveryTest, QueuedRetryCannotAutosaveReplacementWithReusedName)
{
    const auto oldIdentity = document->collaborationIdentity();
    document->openTransaction("queue identity-bound autosave retry");
    object->Label.setValue("old document pending retry");
    flush();
    ASSERT_FALSE(QFileInfo::exists(archivePath()));
    document->commitTransaction();
    Gui::Test::recomputeWithoutBlockingGui(*document);

    // The stable-state retry may already have dispatched during recompute's
    // test wait. Use the owner's close policy before replacing the identity;
    // an executing serializer must retire before direct App close can succeed.
    Gui::AutoSaver::instance()->recoveryWrites().cancelDocument(*document);
    ASSERT_TRUE(processEventsUntil([&] {
        return App::GetApplication().closeDocument(documentName.c_str());
    }));

    App::DocumentInitFlags flags;
    flags.createView = false;
    document = App::GetApplication().newDocument(
        documentName.c_str(), "replacement with reused name", flags);
    ASSERT_NE(document, nullptr);
    guiDocument = Gui::Application::Instance->getDocument(document);
    ASSERT_NE(guiDocument, nullptr);
    object = document->addObject("App::FeatureTest", "ReplacementTarget");
    ASSERT_NE(object, nullptr);
    Gui::Test::recomputeWithoutBlockingGui(*document);
    removeRecoveryOutputs();
    object->Label.setValue("replacement ordinary dirty work");

    // Deliver an old identity explicitly after replacement so the close wait
    // cannot accidentally consume the only stale retry before this assertion.
    bool retried = false;
    QTimer::singleShot(0, QCoreApplication::instance(), [&] {
        Gui::Test::deliverRecoveryRetry(
            documentName, oldIdentity.instanceId, oldIdentity.lifecycleEpoch);
        retried = true;
    });
    ASSERT_TRUE(processEventsUntil([&] {
        return retried && document->executionLane()->isIdle();
    }));
    EXPECT_FALSE(QFileInfo::exists(archivePath()));
    EXPECT_FALSE(QFileInfo::exists(metadataPath()));
}

TEST_F(AutoSaverRecoveryTest, GuiTransactionDefersUntilGroupedUndoFinishes)
{
    document->setMaxUndoStackSize(8);
    document->openTransaction("gui transaction source");
    object->Label.setValue("undo me");
    document->commitTransaction();
    Gui::Test::recomputeWithoutBlockingGui(*document);
    removeRecoveryOutputs();

    bool flushedInsideGuiTransaction = false;
    bool archiveExistedInsideGuiTransaction = true;
    auto connection = document->signalUndo.connect([&](const App::Document&) {
        ASSERT_TRUE(guiDocument->isPerformingTransaction());
        flushedInsideGuiTransaction = true;
        flush();
        archiveExistedInsideGuiTransaction = QFileInfo::exists(archivePath());
    });

    guiDocument->undo(1);
    ASSERT_TRUE(processEventsUntil([&] { return flushedInsideGuiTransaction; }));
    ASSERT_TRUE(processEventsUntil([this] { return !guiDocument->isPerformingTransaction(); }));
    connection.disconnect();

    ASSERT_TRUE(flushedInsideGuiTransaction);
    EXPECT_FALSE(archiveExistedInsideGuiTransaction);
    Gui::Test::recomputeWithoutBlockingGui(*document);
    ASSERT_TRUE(document->canWriteRecoverySnapshot());
    EXPECT_TRUE(waitForRecoveryArchive());
    EXPECT_TRUE(QFileInfo(metadataPath()).isFile());
}

TEST_F(AutoSaverRecoveryTest, FailedWriteRetainsDirtyWorkForNextRetry)
{
    object->Label.setValue("must survive failed recovery write");
    Gui::Test::recomputeWithoutBlockingGui(*document);
    ASSERT_TRUE(document->canWriteRecoverySnapshot());
    ASSERT_TRUE(QDir().mkpath(metadataPath()));
    QFile blocker(QDir(metadataPath()).filePath(QStringLiteral("keep-directory-nonempty")));
    ASSERT_TRUE(blocker.open(QIODevice::WriteOnly));
    ASSERT_EQ(blocker.write("block"), 5);
    blocker.close();

    flush();
    EXPECT_FALSE(QFileInfo(metadataPath()).isFile());

    ASSERT_TRUE(QDir(metadataPath()).removeRecursively());
    flush();
    EXPECT_TRUE(QFileInfo(archivePath()).isFile());
    EXPECT_TRUE(QFileInfo(metadataPath()).isFile());
}

TEST_F(AutoSaverRecoveryTest, SuccessfulAttemptConsumesOnlyItsCapturedDirtyState)
{
    Gui::AutoSaveProperty state(document);
    state.markDirtyForAutosave();
    ASSERT_TRUE(state.beginSaveAttempt());
    EXPECT_FALSE(state.beginSaveAttempt());

    state.markDirtyForAutosave();
    state.finishSuccessfulSaveAttempt();
    EXPECT_TRUE(state.beginSaveAttempt())
        << "a notification received during serialization must remain pending";
    state.finishSuccessfulSaveAttempt();
    EXPECT_FALSE(state.beginSaveAttempt());

    state.markDirtyForAutosave();
    ASSERT_TRUE(state.beginSaveAttempt());
    state.restoreFailedSaveAttempt();
    EXPECT_TRUE(state.beginSaveAttempt()) << "a failed write must not consume dirty work";
    state.finishSuccessfulSaveAttempt();
}

TEST(DocumentRecoveryValidation, CheckZipDataRejectsMissingFile)
{
    EXPECT_EQ(checkZipData(QStringLiteral("Z:/definitely/missing/project.FCStd")),
              ProjectValidationResult::OpenFailed);
}

TEST(DocumentRecoveryValidation, CheckZipDataRejectsEmptyArchive)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());

    const QString path = dir.filePath(QStringLiteral("empty.FCStd"));
    {
        zipios::ZipOutputStream zos(path.toStdString());
        zos.close();
    }

    EXPECT_EQ(checkZipData(path), ProjectValidationResult::InvalidContent);
    EXPECT_EQ(validateProjectArchive(path), ProjectValidationResult::InvalidContent);
}

TEST(DocumentRecoveryValidation, CheckZipDataRejectsGarbageBytes)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());

    const QString path = dir.filePath(QStringLiteral("garbage.FCStd"));
    {
        QFile file(path);
        ASSERT_TRUE(file.open(QIODevice::WriteOnly));
        ASSERT_EQ(file.write("this is not a zip archive"), 25);
    }

    EXPECT_EQ(checkZipData(path), ProjectValidationResult::OpenFailed);
    EXPECT_EQ(validateProjectArchive(path), ProjectValidationResult::OpenFailed);
}

TEST(DocumentRecoveryValidation, CheckZipDataRejectsDirectoryPath)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());

    EXPECT_EQ(checkZipData(dir.path()), ProjectValidationResult::OpenFailed);
    EXPECT_EQ(validateProjectArchive(dir.path()), ProjectValidationResult::OpenFailed);
}

TEST(DocumentRecoveryValidation, CheckZipDataAcceptsMultiEntryArchive)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());

    const QString path =
        writeFcstdLikeZip(dir, QStringLiteral("ok.FCStd"), 8, false, kMinimalDocumentXml);
    EXPECT_EQ(checkZipData(path), ProjectValidationResult::Ok);
}

TEST(DocumentRecoveryValidation, CheckXmlFilesAcceptsDocumentXml)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());

    const QString path =
        writeFcstdLikeZip(dir, QStringLiteral("doc.FCStd"), 0, false, kMinimalDocumentXml);
    EXPECT_EQ(checkXmlFiles(path), ProjectValidationResult::Ok);
    EXPECT_EQ(validateProjectArchive(path), ProjectValidationResult::Ok);
}

TEST(DocumentRecoveryValidation, CheckXmlFilesAcceptsOptionalGuiDocument)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());

    const QString path =
        writeFcstdLikeZip(dir, QStringLiteral("gui.FCStd"), 0, true, kMinimalDocumentXml);
    EXPECT_EQ(checkXmlFiles(path), ProjectValidationResult::Ok);
    EXPECT_EQ(validateProjectArchive(path), ProjectValidationResult::Ok);
}

TEST(DocumentRecoveryValidation, ValidateProjectArchiveAcceptsMultiEntryWithGui)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());

    const QString path =
        writeFcstdLikeZip(dir, QStringLiteral("full.FCStd"), 12, true, kMinimalDocumentXml);
    EXPECT_EQ(checkZipData(path), ProjectValidationResult::Ok);
    EXPECT_EQ(checkXmlFiles(path), ProjectValidationResult::Ok);
    EXPECT_EQ(validateProjectArchive(path), ProjectValidationResult::Ok);
}

TEST(DocumentRecoveryValidation, CheckXmlFilesRejectsMalformedDocumentXml)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());

    const QString path =
        writeFcstdLikeZip(dir, QStringLiteral("bad.FCStd"), 0, false, kMalformedXml);
    EXPECT_EQ(checkXmlFiles(path), ProjectValidationResult::InvalidContent);
    EXPECT_EQ(validateProjectArchive(path), ProjectValidationResult::InvalidContent);
}

TEST(DocumentRecoveryValidation, CheckXmlFilesRejectsMalformedGuiDocumentXml)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());

    const QString path = writeFcstdLikeZip(dir, QStringLiteral("badgui.FCStd"), 0, true,
                                           kMinimalDocumentXml, kMalformedXml);
    EXPECT_EQ(checkXmlFiles(path), ProjectValidationResult::InvalidContent);
    EXPECT_EQ(validateProjectArchive(path), ProjectValidationResult::InvalidContent);
}

TEST(DocumentRecoveryValidation, CheckXmlFilesRejectsMissingDocumentXml)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());

    const QString path = dir.filePath(QStringLiteral("nodoc.FCStd"));
    {
        zipios::ZipOutputStream zos(path.toStdString());
        zos.putNextEntry("Other.xml");
        zos << "<Other/>";
        zos.closeEntry();
        zos.close();
    }

    EXPECT_EQ(checkXmlFiles(path), ProjectValidationResult::InvalidContent);
    EXPECT_EQ(validateProjectArchive(path), ProjectValidationResult::InvalidContent);
}

// Regression: ZipFile::getInputStream() returns heap streams. Without unique_ptr ownership,
// validating a multi-entry FCStd repeatedly exhausts the Windows CRT 512 fopen limit and
// falsely reports OpenFailed. Stress checkZipData (one stream per entry) as the primary leak vector.
TEST(DocumentRecoveryValidation, CheckZipDataDoesNotLeakHandlesAcrossRepeatedValidation)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());

    constexpr int kExtraEntries = 40;
    constexpr int kIterations = 800;  // 40 * 800 >> 512 if streams leaked

    const QString path = writeFcstdLikeZip(dir, QStringLiteral("leakprobe.FCStd"), kExtraEntries,
                                           true, kMinimalDocumentXml);

    for (int i = 0; i < kIterations; ++i) {
        ASSERT_EQ(checkZipData(path), ProjectValidationResult::Ok) << "iteration " << i;
    }

    // Combined pre-check must stay healthy after the zip-only stress.
    EXPECT_EQ(validateProjectArchive(path), ProjectValidationResult::Ok);
}

#ifdef __linux__
// Catches stream ownership regressions even when ulimit -n is high enough that EMFILE never fires.
TEST(DocumentRecoveryValidation, CheckZipDataDoesNotGrowOpenFdCount)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());

    constexpr int kExtraEntries = 30;
    constexpr int kIterations = 400;

    const QString path = writeFcstdLikeZip(dir, QStringLiteral("fdprobe.FCStd"), kExtraEntries,
                                           true, kMinimalDocumentXml);

    // Warm caches / one-time allocations before measuring.
    ASSERT_EQ(checkZipData(path), ProjectValidationResult::Ok);
    ASSERT_EQ(validateProjectArchive(path), ProjectValidationResult::Ok);

    const int fdsBefore = countOpenFds();
    ASSERT_GT(fdsBefore, 0);

    for (int i = 0; i < kIterations; ++i) {
        ASSERT_EQ(checkZipData(path), ProjectValidationResult::Ok) << "iteration " << i;
        ASSERT_EQ(validateProjectArchive(path), ProjectValidationResult::Ok) << "iteration " << i;
    }

    const int fdsAfter = countOpenFds();
    EXPECT_LE(fdsAfter - fdsBefore, 2)
        << "open FD count grew from " << fdsBefore << " to " << fdsAfter
        << " across repeated validation (likely ZipInputStream leak)";
}
#endif

TEST_F(AutoSaverRecoveryTest, ForeignPostconditionDefersRecoveryWithoutPoisoningCommit)
{
    using namespace std::chrono_literals;
    std::optional<App::DocumentSaveOutcome> recoveryOutcome;
    auto connection = document->signalSaveOutcome().connect(
        [&](const App::Document&, const App::DocumentSaveOutcome& outcome) {
            if (outcome.intent == App::DocumentSaveIntent::Recovery) {
                recoveryOutcome = outcome;
            }
        });
    const auto disconnect = qScopeGuard([&] { connection.disconnect(); });
    object->Label.setValue("pending recovery during another document's commit");
    Gui::Test::recomputeWithoutBlockingGui(*document);
    QCoreApplication::processEvents(QEventLoop::AllEvents);
    ASSERT_TRUE(document->canWriteRecoverySnapshot());

    App::DocumentInitFlags flags;
    flags.createView = false;
    const auto foreignName = App::GetApplication().getUniqueDocumentName("foreignPostcondition");
    auto* foreign = App::GetApplication().newDocument(foreignName.c_str(), "foreign", flags);
    ASSERT_NE(foreign, nullptr);
    const auto closeForeign = qScopeGuard([&] {
        App::GetApplication().closeDocument(foreignName.c_str());
    });
    std::promise<void> entered;
    auto enteredFuture = entered.get_future();
    std::promise<void> release;
    auto released = release.get_future();
    auto audit = foreign->executionLane()->postToOwner([&] {
        foreign->beginCollaborationReadOnlyPostconditionAudit();
        const auto endAudit = qScopeGuard([&] {
            foreign->endCollaborationAtomicPresentationAudit();
        });
        entered.set_value();
        released.wait();
    });
    bool didRelease = false;
    auto releaseAudit = [&] {
        if (!didRelease) {
            release.set_value();
            didRelease = true;
        }
        audit.wait();
    };
    const auto finishAudit = qScopeGuard(releaseAudit);
    ASSERT_EQ(enteredFuture.wait_for(5s), std::future_status::ready);

    // Exercise production's asynchronous scheduler, not the synchronous test
    // flush helper. No recovery IO may poison an unrelated read-only audit.
    Gui::AutoSaver::instance()->flushPendingSave(QString::fromStdString(documentName));
    // Pending recovery now retains its lane work while waiting for a fair
    // reservation. It must not serialize or report an outcome under the audit.
    ASSERT_FALSE(document->executionLane()->isIdle());
    const bool violated = foreign->collaborationAtomicPresentationAuditViolated();
    EXPECT_FALSE(QFileInfo::exists(archivePath()));
    releaseAudit();
    ASSERT_FALSE(violated) << "background recovery must not invalidate another document's commit";

    ASSERT_TRUE(processEventsUntil([&] {
        return QFileInfo::exists(archivePath()) && QFileInfo::exists(metadataPath())
            && recoveryOutcome && recoveryOutcome->fileWritten;
    })) << "deferred recovery must resume after native admission is released";
}

TEST_F(AutoSaverRecoveryTest, RecoveryRetainsEligibilityUnderTransactionLock)
{
    bool reported = false;
    auto connection = document->signalSaveOutcome().connect(
        [&](const App::Document&, const App::DocumentSaveOutcome& outcome) {
            reported = outcome.intent == App::DocumentSaveIntent::Recovery && outcome.fileWritten;
        });
    const auto disconnect = qScopeGuard([&] { connection.disconnect(); });
    document->lockTransaction();
    const auto unlock = qScopeGuard([&] { document->unlockTransaction(); });
    ASSERT_TRUE(document->canWriteRecoverySnapshot());
    ASSERT_FALSE(document->getMutationReadiness().ready);
    Gui::AutoSaver::instance()->flushPendingSave(QString::fromStdString(documentName));
    ASSERT_TRUE(processEventsUntil([&] { return QFileInfo::exists(metadataPath()) && reported; }));
}

TEST_F(AutoSaverRecoveryTest, ClosedDocumentCompletionCannotResetReplacementAttempt)
{
    const auto oldIdentity = document->collaborationIdentity();
    App::GetApplication().closeDocument(documentName.c_str());
    document = App::GetApplication().newDocument(documentName.c_str());
    object = document->addObject("App::FeatureTest", "Replacement");
    Gui::Test::recomputeWithoutBlockingGui(*document);
    QCoreApplication::processEvents();
    ASSERT_TRUE(Gui::Test::beginAutoSaveAttempt(*document));
    Gui::Test::deliverRecoveryCompletion(
        documentName, oldIdentity.instanceId, oldIdentity.lifecycleEpoch);
    EXPECT_FALSE(Gui::Test::beginAutoSaveAttempt(*document))
        << "late completion must leave the replacement's in-flight attempt alone";
}

TEST_F(AutoSaverRecoveryTest, TimedOutRecoveryWaitCanFinishAfterCallerReturns)
{
    using namespace std::chrono_literals;
    auto lane = document->executionLane()->shared_from_this();
    std::promise<void> entered, release;
    auto enteredFuture = entered.get_future();
    auto released = release.get_future();
    auto blocker = lane->postToOwner([&] {
        entered.set_value();
        released.wait();
    });
    bool didRelease = false;
    const auto releaseWorker = [&] {
        if (!didRelease) {
            release.set_value();
            didRelease = true;
        }
    };
    // Even an assertion failure must unblock the owner before fixture teardown.
    const auto cleanup = qScopeGuard([&] {
        releaseWorker();
        if (blocker.valid()) {
            blocker.wait();
        }
        EXPECT_TRUE(processEventsUntil([&] {
            return lane->isIdle() && !document->collaborationService().closeAdmissionActive();
        }));
    });
    ASSERT_EQ(enteredFuture.wait_for(5s), std::future_status::ready);

    // The owner cannot start the write until after this call has thrown. Both
    // the helper's stack and these temporary options are gone when it resumes.
    EXPECT_THROW(
        Gui::Test::writeRecoverySnapshotAwaitingOwnerThread(*document, {}, 10ms),
        Base::RuntimeError);
    EXPECT_FALSE(lane->isIdle());
    EXPECT_FALSE(QFileInfo(archivePath()).isFile());
    EXPECT_FALSE(App::GetApplication().closeDocument(documentName.c_str()))
        << "the timed-out write must retain document lifetime until completion";
    EXPECT_EQ(App::GetApplication().getDocument(documentName.c_str()), document);

    releaseWorker();
    blocker.get();
    ASSERT_TRUE(processEventsUntil([&] {
        return lane->isIdle() && !document->collaborationService().closeAdmissionActive();
    }));
    EXPECT_TRUE(QFileInfo(archivePath()).isFile());
    EXPECT_TRUE(QFileInfo(metadataPath()).isFile());
}

TEST_F(AutoSaverRecoveryTest, WorkerAdmissionRaceWaitsWithoutReportingFailedWrite)
{
    using namespace std::chrono_literals;
    auto* lane = document->executionLane();
    auto entered = std::make_shared<std::promise<void>>();
    std::promise<void> release;
    auto enteredFuture = entered->get_future();
    auto released = release.get_future().share();
    auto blocker = lane->postToOwner([entered, released] {
        entered->set_value();
        released.wait();
    });
    bool didRelease = false;
    const auto releaseWorker = [&] {
        if (!didRelease) {
            release.set_value();
            didRelease = true;
        }
    };
    const auto cleanup = qScopeGuard([&] {
        releaseWorker();
        blocker.wait();
    });
    ASSERT_EQ(enteredFuture.wait_for(5s), std::future_status::ready);
    bool completed = false, written = false;
    App::DocumentInitFlags flags;
    flags.createView = false;
    auto* foreign = App::GetApplication().newDocument("workerAdmissionForeign", "foreign", flags);
    App::beginCollaborationReadOnlyMutationTarget(*foreign);
    Gui::scheduleRecoverySnapshotWrite(*document, {}, [&](bool result, std::exception_ptr failure) {
        completed = true;
        written = result;
        EXPECT_EQ(failure, nullptr);
    });
    releaseWorker();
    blocker.wait();
    // Old code returns false from the worker while admission is held. A fair
    // reservation retains the write instead of declaring an IO failure.
    const auto deadline = std::chrono::steady_clock::now() + 100ms;
    while (std::chrono::steady_clock::now() < deadline) {
        QCoreApplication::processEvents();
        std::this_thread::sleep_for(1ms);
    }
    EXPECT_FALSE(completed);
    App::endCollaborationReadOnlyMutationTarget(*foreign);
    ASSERT_TRUE(processEventsUntil([&] { return completed; }));
    EXPECT_TRUE(written);
    App::GetApplication().closeDocument("workerAdmissionForeign");
}

TEST_F(AutoSaverRecoveryTest, PendingRecoveryGetsFairAdmissionUnderSustainedContention)
{
    bool reported = false;
    auto connection = document->signalSaveOutcome().connect(
        [&](const App::Document&, const App::DocumentSaveOutcome& outcome) {
            reported = outcome.intent == App::DocumentSaveIntent::Recovery && outcome.fileWritten;
        });
    const auto disconnect = qScopeGuard([&] { connection.disconnect(); });
    App::DocumentInitFlags flags;
    flags.createView = false;
    auto* foreign = App::GetApplication().newDocument("fairAdmissionForeign", "foreign", flags);
    const auto close = qScopeGuard([&] { App::GetApplication().closeDocument("fairAdmissionForeign"); });
    App::beginCollaborationReadOnlyMutationTarget(*foreign);
    Gui::AutoSaver::instance()->flushPendingSave(QString::fromStdString(documentName));
    App::endCollaborationReadOnlyMutationTarget(*foreign);
    bool saved = false;
    // No idle timer gap: repeated foreign commands must yield to queued recovery.
    for (int attempt = 0; attempt < 100 && !saved; ++attempt) {
        bool admitted = false;
        try {
            App::beginCollaborationReadOnlyMutationTarget(*foreign);
            admitted = true;
        }
        catch (const App::LivePresentationRefreshInProgress&) {}
        QCoreApplication::processEvents();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        if (admitted) {
            App::endCollaborationReadOnlyMutationTarget(*foreign);
        }
        saved = QFileInfo::exists(metadataPath()) && reported;
    }
    EXPECT_TRUE(saved) << "pending recovery was starved by repeated mutation admission";
    // Let the asynchronous completion retire before fixture teardown.
    ASSERT_TRUE(processEventsUntil([&] { return QFileInfo::exists(metadataPath()) && reported; }));
}

TEST_F(AutoSaverRecoveryTest, CompletionAdmissionRaceRetainsAttemptUntilReporting)
{
    const auto identity = document->collaborationIdentity();
    ASSERT_TRUE(Gui::Test::beginAutoSaveAttempt(*document));
    App::DocumentInitFlags flags;
    flags.createView = false;
    auto* foreign = App::GetApplication().newDocument("completionAdmissionForeign", "foreign", flags);
    App::beginCollaborationReadOnlyMutationTarget(*foreign);
    Gui::Test::deliverRecoveryCompletion(documentName, identity.instanceId, identity.lifecycleEpoch);
    EXPECT_FALSE(Gui::Test::beginAutoSaveAttempt(*document));
    App::endCollaborationReadOnlyMutationTarget(*foreign);
    // A queued completion must get a turn before another foreign command.
    bool admitted = false;
    try {
        App::beginCollaborationReadOnlyMutationTarget(*foreign);
        admitted = true;
    }
    catch (const App::LivePresentationRefreshInProgress&) {}
    EXPECT_FALSE(admitted);
    if (admitted) App::endCollaborationReadOnlyMutationTarget(*foreign);
    ASSERT_TRUE(processEventsUntil([&] { return Gui::Test::beginAutoSaveAttempt(*document); }));
    App::GetApplication().closeDocument("completionAdmissionForeign");
}

TEST_F(AutoSaverRecoveryTest, CompletionDoesNotBlockAlreadyActiveDocumentLane)
{
    using namespace std::chrono_literals;
    const auto identity = document->collaborationIdentity();
    ASSERT_TRUE(Gui::Test::beginAutoSaveAttempt(*document));
    auto* lane = document->executionLane();
    std::promise<void> entered, release;
    auto enteredFuture = entered.get_future();
    auto released = release.get_future();
    auto busy = lane->postToOwner([&] {
        lane->beginRecoverySnapshotOwnerWork();
        const auto finish = qScopeGuard([&] { lane->endRecoverySnapshotOwnerWork(); });
        entered.set_value();
        released.wait();
    });
    const auto finishBusy = qScopeGuard([&] { release.set_value(); busy.wait(); });
    ASSERT_EQ(enteredFuture.wait_for(5s), std::future_status::ready);
    Gui::Test::deliverRecoveryCompletion(documentName, identity.instanceId, identity.lifecycleEpoch);
    // A pending completion cannot hold process admission hostage to a busy
    // lane: that lane may need mutation admission itself in order to finish.
    bool admitted = false;
    try {
        App::beginCollaborationReadOnlyMutationTarget(*document);
        admitted = true;
    }
    catch (const App::LivePresentationRefreshInProgress&) {}
    EXPECT_TRUE(admitted);
    if (admitted) App::endCollaborationReadOnlyMutationTarget(*document);
}


TEST_F(AutoSaverRecoveryTest, RecoveryOwnerRejectsDuplicateDocumentWrite)
{
    using namespace std::chrono_literals;
    Gui::RecoveryWriteExecutor owner;
    auto lane = document->executionLane()->shared_from_this();
    std::promise<void> entered, release;
    auto enteredFuture = entered.get_future();
    auto released = release.get_future();
    auto blocker = lane->postToOwner([&] { entered.set_value(); released.wait(); });
    bool completed = false;
    const auto cleanup = qScopeGuard([&] {
        release.set_value(); blocker.wait();
        EXPECT_TRUE(processEventsUntil([&] { return completed; }));
    });
    ASSERT_EQ(enteredFuture.wait_for(5s), std::future_status::ready);
    EXPECT_TRUE(owner.schedule(*document, {}, [&](bool, std::exception_ptr) { completed = true; }));
    EXPECT_FALSE(owner.schedule(*document, {}, [](bool, std::exception_ptr) {}));
}

TEST_F(AutoSaverRecoveryTest, RecoveryOwnerClosePendingWriteDropsCompletion)
{
    using namespace std::chrono_literals;
    Gui::RecoveryWriteExecutor owner;
    auto lane = document->executionLane()->shared_from_this();
    std::promise<void> entered, release;
    auto enteredFuture = entered.get_future();
    auto released = release.get_future();
    auto blocker = lane->postToOwner([&] { entered.set_value(); released.wait(); });
    bool called = false;
    bool didRelease = false;
    const auto cleanup = qScopeGuard([&] {
        if (!didRelease) release.set_value();
        blocker.wait();
        EXPECT_TRUE(processEventsUntil([&] { return lane->isIdle(); }));
        owner.shutdown();
    });
    ASSERT_EQ(enteredFuture.wait_for(5s), std::future_status::ready);
    ASSERT_TRUE(owner.schedule(*document, {}, [&](bool, std::exception_ptr) { called = true; }));
    // Direct close must refuse while a queued write retains document access.
    EXPECT_FALSE(App::GetApplication().closeDocument(documentName.c_str()));
    owner.cancelDocument(*document);
    release.set_value(); didRelease = true; blocker.wait();
    ASSERT_TRUE(processEventsUntil([&] { return lane->isIdle(); }));
    ASSERT_TRUE(processEventsUntil([&] {
        return App::GetApplication().closeDocument(documentName.c_str());
    }));
    document = nullptr; guiDocument = nullptr; object = nullptr;
    QCoreApplication::processEvents();
    EXPECT_FALSE(called);
}

TEST_F(AutoSaverRecoveryTest, RecoveryOwnerShutdownIsBoundedAndDropsCallbacks)
{
    using namespace std::chrono_literals;
    auto owner = std::make_unique<Gui::RecoveryWriteExecutor>();
    auto lane = document->executionLane()->shared_from_this();
    std::promise<void> entered, release;
    auto enteredFuture = entered.get_future();
    auto released = release.get_future();
    auto blocker = lane->postToOwner([&] { entered.set_value(); released.wait(); });
    bool called = false;
    bool didRelease = false;
    const auto cleanup = qScopeGuard([&] {
        if (!didRelease) release.set_value();
        blocker.wait();
        EXPECT_TRUE(processEventsUntil([&] { return lane->isIdle(); }));
    });
    ASSERT_EQ(enteredFuture.wait_for(5s), std::future_status::ready);
    ASSERT_TRUE(owner->schedule(*document, {}, [&](bool, std::exception_ptr) { called = true; }));
    const auto start = std::chrono::steady_clock::now();
    EXPECT_FALSE(owner->shutdown(20ms));
    EXPECT_LT(std::chrono::steady_clock::now() - start, 500ms);
    EXPECT_FALSE(owner->schedule(*document, {}, [](bool, std::exception_ptr) {}));
    owner.reset();
    // Unblock after destroying the owner, then close before servicing completion.
    release.set_value(); didRelease = true; blocker.wait();
    auto barrier = lane->postToOwner([] {});
    ASSERT_EQ(barrier.wait_for(5s), std::future_status::ready);
    ASSERT_TRUE(processEventsUntil([&] {
        return App::GetApplication().closeDocument(documentName.c_str());
    }));
    document = nullptr; guiDocument = nullptr; object = nullptr;
    QCoreApplication::processEvents();
    EXPECT_FALSE(called);
}

TEST_F(AutoSaverRecoveryTest, RecoveryOwnerHonoursGlobalDispatchCap)
{
    using namespace std::chrono_literals;
    Gui::RecoveryWriteExecutor owner(nullptr, 1);
    auto lane = document->executionLane()->shared_from_this();
    std::promise<void> entered, release;
    auto enteredFuture = entered.get_future();
    auto released = release.get_future();
    auto blocker = lane->postToOwner([&] { entered.set_value(); released.wait(); });
    bool releasedOnce = false;
    App::DocumentInitFlags flags; flags.createView = false;
    auto* second = App::GetApplication().newDocument("recoveryCapSecond", "second", flags);
    second->addObject("App::FeatureTest", "Target");
    Gui::Test::recomputeWithoutBlockingGui(*second);
    const auto secondArchive = QDir(QString::fromUtf8(second->TransientDir.getValue()))
        .filePath(QStringLiteral("fc_recovery_file.fcstd"));
    bool firstDone = false, secondDone = false;
    const auto cleanup = qScopeGuard([&] {
        if (!releasedOnce) release.set_value();
        blocker.wait();
        EXPECT_TRUE(processEventsUntil([&] { return firstDone && secondDone; }));
        closeRecoveryBlockerDocument("recoveryCapSecond");
    });
    ASSERT_EQ(enteredFuture.wait_for(5s), std::future_status::ready);
    ASSERT_TRUE(owner.schedule(*document, {}, [&](bool, std::exception_ptr) { firstDone = true; }));
    ASSERT_TRUE(owner.schedule(*second, {}, [&](bool, std::exception_ptr) { secondDone = true; }));
    // The cap bounds lane dispatches, including writers waiting for admission.
    // With an unbounded worker per document this marker is stuck behind the
    // second recovery's acquire(), even though global IO is already serialized.
    const auto deadline = std::chrono::steady_clock::now() + 100ms;
    while (std::chrono::steady_clock::now() < deadline) {
        QCoreApplication::processEvents(); std::this_thread::sleep_for(1ms);
    }
    auto marker = second->executionLane()->postToOwner([] {});
    EXPECT_EQ(marker.wait_for(100ms), std::future_status::ready);
    EXPECT_FALSE(QFileInfo::exists(secondArchive));
    EXPECT_FALSE(secondDone);
    release.set_value(); releasedOnce = true; blocker.wait();
    ASSERT_TRUE(processEventsUntil([&] { return firstDone && secondDone; }));
    EXPECT_TRUE(QFileInfo::exists(secondArchive));
}

TEST_F(AutoSaverRecoveryTest, RecoveryOwnerFinishedWriteFreesItsSlotBeforeCompletionPoll)
{
    using namespace std::chrono_literals;
    Gui::RecoveryWriteExecutor owner(nullptr, 1);
    App::DocumentInitFlags flags; flags.createView = false;
    const auto name = App::GetApplication().getUniqueDocumentName("recoverySlotSecond");
    auto* second = App::GetApplication().newDocument(name.c_str(), "second", flags);
    second->addObject("App::FeatureTest", "Target");
    Gui::Test::recomputeWithoutBlockingGui(*second);
    const auto secondArchive = QDir(QString::fromUtf8(second->TransientDir.getValue()))
                                   .filePath(QStringLiteral("fc_recovery_file.fcstd"));
    const auto firstLane = document->executionLane()->shared_from_this();
    const auto secondLane = second->executionLane()->shared_from_this();
    bool firstDone = false, secondDone = false;
    bool firstWritten = false, secondWritten = false;
    std::exception_ptr firstFailure, secondFailure;
    const auto cleanup = qScopeGuard([&] {
        if (auto* liveFirst = App::GetApplication().getDocument(documentName.c_str())) {
            owner.cancelDocument(*liveFirst);
        }
        if (auto* liveSecond = App::GetApplication().getDocument(name.c_str())) {
            owner.cancelDocument(*liveSecond);
        }
        EXPECT_TRUE(waitForLaneCloseAdmission(firstLane));
        closeRecoveryBlockerDocument(name);
    });
    // Service only marshalled work: without Qt timers nothing polls the owner.
    // The FIFO lane barrier retires after the scheduled write task has published
    // its future; lane idle alone can be observed before the job future is ready.
    const auto waitForLaneBarrier = [](const std::shared_ptr<App::DocumentExecutionLane>& lane) {
        auto barrier = lane->postToOwner([] {});
        const auto deadline = std::chrono::steady_clock::now() + tests::scaledTimeout(5s);
        while (barrier.wait_for(0ms) != std::future_status::ready
               && std::chrono::steady_clock::now() < deadline) {
            App::MainThreadSignalConfig::serviceMarshalledTasks(2ms);
        }
        if (barrier.wait_for(0ms) != std::future_status::ready) {
            return false;
        }
        barrier.get();
        return true;
    };
    ASSERT_TRUE(owner.schedule(*document, {}, [&](bool result, std::exception_ptr failure) {
        firstWritten = result;
        firstFailure = failure;
        firstDone = true;
    }));
    ASSERT_TRUE(waitForLaneBarrier(firstLane));
    ASSERT_FALSE(QFileInfo::exists(secondArchive));
    ASSERT_TRUE(owner.schedule(*second, {}, [&](bool result, std::exception_ptr failure) {
        secondWritten = result;
        secondFailure = failure;
        secondDone = true;
    }));
    ASSERT_TRUE(waitForLaneBarrier(secondLane));
    EXPECT_EQ(validateProjectArchive(secondArchive), ProjectValidationResult::Ok)
        << "the finished first write still holds the only slot";
    EXPECT_FALSE(firstDone);
    EXPECT_FALSE(secondDone);
    EXPECT_TRUE(processEventsUntil([&] { return firstDone && secondDone; }));
    EXPECT_TRUE(firstWritten);
    EXPECT_EQ(firstFailure, nullptr);
    EXPECT_TRUE(secondWritten);
    EXPECT_EQ(secondFailure, nullptr);
}

TEST_F(AutoSaverRecoveryTest, RecoveryOwnerPreservesArchiveAndMetadata)
{
    Gui::RecoveryWriteExecutor owner;
    bool completed = false, written = false;
    std::exception_ptr error;
    ASSERT_TRUE(owner.schedule(*document, {}, [&](bool result, std::exception_ptr failure) {
        written = result; error = failure; completed = true;
    }));
    ASSERT_TRUE(processEventsUntil([&] { return completed; }));
    EXPECT_TRUE(written); EXPECT_EQ(error, nullptr);
    EXPECT_EQ(validateProjectArchive(archivePath()), ProjectValidationResult::Ok);
    QFile metadata(metadataPath()); ASSERT_TRUE(metadata.open(QIODevice::ReadOnly));
    const auto xml = metadata.readAll();
    EXPECT_TRUE(xml.contains("<AutoRecovery SchemaVersion=\"1\">"));
    EXPECT_TRUE(xml.contains("<CollaborationProvenance SchemaVersion=\"1\">"));
}

TEST_F(AutoSaverRecoveryTest, RecoveryOwnerShutdownWhileAdmissionBlockedRetainsDocument)
{
    using namespace std::chrono_literals;
    Gui::RecoveryWriteExecutor owner;
    auto lane = document->executionLane()->shared_from_this();
    App::DocumentInitFlags flags; flags.createView = false;
    auto* foreign = App::GetApplication().newDocument("recoveryShutdownForeign", "foreign", flags);
    bool admitted = false, called = false;
    const auto cleanup = qScopeGuard([&] {
        if (admitted) App::endCollaborationReadOnlyMutationTarget(*foreign);
        owner.shutdown();
        EXPECT_TRUE(waitForLaneCloseAdmission(lane));
        closeRecoveryBlockerDocument("recoveryShutdownForeign");
    });
    App::beginCollaborationReadOnlyMutationTarget(*foreign); admitted = true;
    ASSERT_TRUE(owner.schedule(*document, {}, [&](bool, std::exception_ptr) { called = true; }));
    // This marker is queued behind the writer, which cannot acquire admission.
    auto barrier = lane->postToOwner([] {});
    ASSERT_EQ(barrier.wait_for(100ms), std::future_status::timeout);
    const auto start = std::chrono::steady_clock::now();
    EXPECT_FALSE(owner.shutdown(20ms));
    EXPECT_LT(std::chrono::steady_clock::now() - start, 500ms);
    EXPECT_FALSE(App::GetApplication().closeDocument(documentName.c_str()))
        << "the executing task must retain its own lifecycle pin after owner shutdown";
    App::endCollaborationReadOnlyMutationTarget(*foreign); admitted = false;
    ASSERT_EQ(barrier.wait_for(5s), std::future_status::ready);
    ASSERT_TRUE(processEventsUntil([&] {
        return App::GetApplication().closeDocument(documentName.c_str());
    }));
    document = nullptr; guiDocument = nullptr; object = nullptr;
    QCoreApplication::processEvents();
    EXPECT_FALSE(called);
}

TEST_F(AutoSaverRecoveryTest, RecoveryOwnerIngressCloseCancelsPendingWrite)
{
    using namespace std::chrono_literals;
    auto lane = document->executionLane()->shared_from_this();
    std::promise<void> entered, release;
    auto enteredFuture = entered.get_future();
    auto released = release.get_future();
    auto blocker = lane->postToOwner([&] { entered.set_value(); released.wait(); });
    bool called = false, didRelease = false;
    const auto cleanup = qScopeGuard([&] {
        if (!didRelease) release.set_value();
        blocker.wait();
        EXPECT_TRUE(processEventsUntil([&] { return lane->isIdle(); }));
    });
    ASSERT_EQ(enteredFuture.wait_for(5s), std::future_status::ready);
    Gui::scheduleRecoverySnapshotWrite(*document, {}, [&](bool, std::exception_ptr) { called = true; });
    ASSERT_TRUE(Gui::submitDocumentClose(*document, /*allowApplicationClose=*/false));
    release.set_value(); didRelease = true; blocker.wait();
    ASSERT_TRUE(processEventsUntil([&] {
        return !App::GetApplication().getDocument(documentName.c_str());
    }));
    document = nullptr; guiDocument = nullptr; object = nullptr;
    QCoreApplication::processEvents();
    EXPECT_FALSE(called);
}

TEST_F(RecoveryGuiTest, IngressClosesDocumentWithoutExecutionLane)
{
    App::DocumentInitFlags flags;
    flags.createView = false;
    const auto name = App::GetApplication().getUniqueDocumentName("recoverySynchronousClose");
    auto* doc = App::GetApplication().newDocument(name.c_str(), "synchronous close", flags);
    ASSERT_NE(doc, nullptr);
    const auto cleanup = qScopeGuard([&] {
        if (auto* remaining = App::GetApplication().getDocument(name.c_str())) {
            remaining->setClosable(true);
            App::GetApplication().closeDocument(name.c_str());
        }
    });
    doc->shutdownExecutionLane();
    ASSERT_EQ(doc->executionLane(), nullptr);
    doc->setClosable(false);
    EXPECT_TRUE(Gui::submitDocumentClose(*doc, /*allowApplicationClose=*/false));
    EXPECT_EQ(App::GetApplication().getDocument(name.c_str()), nullptr);
}

TEST_F(AutoSaverRecoveryTest, GuardedGuiCloseLeavesQueuedRecoveryWriteRunnable)
{
    using namespace std::chrono_literals;
    auto& owner = Gui::AutoSaver::instance()->recoveryWrites();
    App::DocumentInitFlags flags;
    flags.createView = false;
    std::vector<App::Document*> blockers;
    std::vector<std::string> blockerNames;
    std::vector<std::future<void>> tasks;
    std::promise<void> release;
    auto released = release.get_future().share();
    bool releasedOnce = false;
    const auto releaseBlockers = [&] {
        if (!releasedOnce) {
            release.set_value();
            releasedOnce = true;
        }
    };
    const auto cleanup = qScopeGuard([&] {
        // A failed assertion destroys the fixture completion's captures before
        // this guard runs. Cancel that write before releasing blockers or pumping.
        if (auto* target = App::GetApplication().getDocument(documentName.c_str())) {
            owner.cancelDocument(*target);
        }
        for (const auto& name : blockerNames) {
            if (auto* doc = App::GetApplication().getDocument(name.c_str())) {
                owner.cancelDocument(*doc);
            }
        }
        releaseBlockers();
        for (auto& task : tasks) {
            if (task.valid() && task.wait_for(5s) != std::future_status::ready) {
                std::fputs(
                    "guarded close test owner task did not drain during cleanup\n",
                    stderr);
                std::abort();
            }
        }
        for (const auto& name : blockerNames) {
            closeRecoveryBlockerDocument(name);
        }
    });
    for (int i = 0; i < 2; ++i) {
        const auto name = App::GetApplication().getUniqueDocumentName("recoveryCloseCap");
        auto* doc = App::GetApplication().newDocument(name.c_str(), "cap blocker", flags);
        ASSERT_NE(doc, nullptr);
        blockerNames.push_back(doc->getName());
        blockers.push_back(doc);
        ASSERT_NE(doc->addObject("App::FeatureTest", "Target"), nullptr);
        Gui::Test::recomputeWithoutBlockingGui(*doc);
    }
    for (auto* doc : blockers) {
        // The task owns the promise. A timed-out readiness check returns before
        // this guard waits, and a stack promise would already be gone.
        auto entered = std::make_shared<std::promise<void>>();
        auto ready = entered->get_future();
        tasks.push_back(doc->executionLane()->postToOwner([entered, released] {
            entered->set_value();
            released.wait();
        }));
        ASSERT_EQ(ready.wait_for(5s), std::future_status::ready);
        ASSERT_TRUE(owner.schedule(*doc, {}, [](bool, std::exception_ptr) {}));
    }
    // Both dispatch slots are occupied, so this write is queued with no lane task.
    bool called = false;
    bool written = false;
    ASSERT_TRUE(owner.schedule(*document, {}, [&](bool result, std::exception_ptr) {
        written = result;
        called = true;
    }));
    ASSERT_FALSE(called);
    ASSERT_TRUE(document->isClosable());
    document->setClosable(false);
    const auto restoreClosable = qScopeGuard([&] {
        if (auto* current = App::GetApplication().getDocument(documentName.c_str())) {
            current->setClosable(true);
        }
    });
    ASSERT_FALSE(Gui::submitDocumentClose(*document, /*allowApplicationClose=*/false));
    ASSERT_EQ(App::GetApplication().getDocument(documentName.c_str()), document);
    EXPECT_FALSE(called);
    document->setClosable(true);
    {
        App::Document::CloseExclusionScope guard(*document);
        ASSERT_TRUE(document->isCloseExcluded());
        EXPECT_FALSE(Gui::submitDocumentClose(*document, /*allowApplicationClose=*/false));
        EXPECT_EQ(App::GetApplication().getDocument(documentName.c_str()), document);
        EXPECT_FALSE(called);
        releaseBlockers();
        ASSERT_TRUE(processEventsUntil([&] { return called; }));
        EXPECT_TRUE(written);
        EXPECT_EQ(App::GetApplication().getDocument(documentName.c_str()), document);
        EXPECT_TRUE(document->isCloseExcluded());
    }
    ASSERT_FALSE(document->isCloseExcluded());
    ASSERT_TRUE(document->executionLane()->isIdle());
    ASSERT_TRUE(Gui::submitDocumentClose(*document, /*allowApplicationClose=*/false));
    ASSERT_TRUE(processEventsUntil([&] {
        return !App::GetApplication().getDocument(documentName.c_str());
    }));
    document = nullptr;
    guiDocument = nullptr;
    object = nullptr;
}

TEST_F(AutoSaverRecoveryTest, CleanupCancelsUnpolledCompletionBeforeLocalsExpire)
{
    using namespace std::chrono_literals;
    auto called = std::make_shared<bool>(false);
    ASSERT_TRUE(Gui::scheduleRecoverySnapshotWrite(*document, {},
        [called](bool, std::exception_ptr) { *called = true; }));
    auto lane = document->executionLane()->shared_from_this();
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (!lane->isIdle() && std::chrono::steady_clock::now() < deadline) {
        App::MainThreadSignalConfig::serviceMarshalledTasks(2ms);
    }
    ASSERT_TRUE(lane->isIdle());
    // Make the executor's 10 ms poll due without dispatching its callback.
    std::this_thread::sleep_for(20ms);
    ASSERT_FALSE(*called);

    // Exercise the same cleanup used after an assertion returns from a test.
    // Own the probe so a broken cleanup reports a failure instead of corrupting
    // the stack of the next test that services the completion timer.
    cleanupDocument();
    EXPECT_EQ(App::GetApplication().getDocument(documentName.c_str()), nullptr);
    bool polled = false;
    QTimer timer;
    timer.setSingleShot(true);
    QObject::connect(&timer, &QTimer::timeout, [&] { polled = true; });
    timer.start(30);
    ASSERT_TRUE(processEventsUntil([&] { return polled; }));
    EXPECT_FALSE(*called);
}

void AutoSaverRecoveryTest::verifyCloseBeforeCompletionPoll(ClosePath path)
{
    using namespace std::chrono_literals;
    auto lane = document->executionLane()->shared_from_this();
    auto& owner = Gui::AutoSaver::instance()->recoveryWrites();
    const auto cancelOnFailure = qScopeGuard([&] {
        if (auto* doc = App::GetApplication().getDocument(documentName.c_str())) {
            owner.cancelDocument(*doc);
        }
    });
    bool called = false;
    ASSERT_TRUE(Gui::scheduleRecoverySnapshotWrite(*document, {},
        [&](bool, std::exception_ptr) { called = true; }));
    auto barrier = lane->postToOwner([] {});
    // Service serialization's marshalled GUI work, but never the executor's
    // Qt completion timer. The write retires while its GUI pin remains held.
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    // The marker's future becomes ready before the lane retires its active
    // task. Wait for both without dispatching the Qt completion timer.
    while ((barrier.wait_for(0ms) != std::future_status::ready || !lane->isIdle())
           && std::chrono::steady_clock::now() < deadline) {
        App::MainThreadSignalConfig::serviceMarshalledTasks(2ms);
    }
    ASSERT_EQ(barrier.wait_for(0ms), std::future_status::ready);
    ASSERT_TRUE(lane->isIdle());
    ASSERT_TRUE(QFileInfo::exists(metadataPath()));
    ASSERT_TRUE(document->collaborationService().closeAdmissionActive());
    ASSERT_FALSE(called);
    if (path == ClosePath::Direct) {
        EXPECT_TRUE(App::GetApplication().closeDocument(documentName.c_str()));
    }
    else {
        const auto submitClose = [&] {
            Base::PyGILStateLocker gil;
            Py::Object pythonDocument(document->getPyObject(), true);
            Py::Object handle = pythonDocument.callMemberFunction("closeAsync");
            Py::Dict status(handle.callMemberFunction("status"));
            return App::DocumentCommandHandle(
                Py::Long(status.getItem("id")).as_long(), document->executionHandle().identity());
        };
        App::DocumentCommandHandle closeHandle;
        if (path == ClosePath::WorkerAsync) {
            auto submitted = std::async(std::launch::async, [&] {
                EXPECT_FALSE(App::MainThreadSignalConfig::isMainThread());
                return submitClose();
            });
            ASSERT_EQ(submitted.wait_for(5s), std::future_status::ready);
            closeHandle = submitted.get();
        }
        else {
            closeHandle = submitClose();
        }
        const auto closeDeadline = std::chrono::steady_clock::now() + 5s;
        while (!closeHandle.status().terminal()
               && std::chrono::steady_clock::now() < closeDeadline) {
            App::MainThreadSignalConfig::serviceMarshalledTasks(2ms);
        }
        EXPECT_EQ(closeHandle.status().state, App::DocumentCommandState::Completed)
            << closeHandle.status().diagnostic;
    }
    ASSERT_EQ(App::GetApplication().getDocument(documentName.c_str()), nullptr);
    document = nullptr; guiDocument = nullptr; object = nullptr;
    QCoreApplication::processEvents();
    EXPECT_FALSE(called);
}

TEST_F(AutoSaverRecoveryTest, RecoveryOwnerAsyncCloseBeforeCompletionPoll)
{
    verifyCloseBeforeCompletionPoll(ClosePath::GuiAsync);
}

TEST_F(AutoSaverRecoveryTest, RecoveryOwnerWorkerAsyncCloseBeforeCompletionPoll)
{
    verifyCloseBeforeCompletionPoll(ClosePath::WorkerAsync);
}

TEST_F(AutoSaverRecoveryTest, RecoveryOwnerDirectCloseBeforeCompletionPoll)
{
    verifyCloseBeforeCompletionPoll(ClosePath::Direct);
}

TEST_F(AutoSaverRecoveryTest, RecoveryOwnerPythonCloseCancelsUndispatchedThirdWrite)
{
    using namespace std::chrono_literals;
    auto& owner = Gui::AutoSaver::instance()->recoveryWrites();
    App::DocumentInitFlags flags; flags.createView = false;
    std::vector<App::Document*> blockers;
    std::vector<std::string> blockerNames;
    std::vector<std::future<void>> tasks;
    std::promise<void> release;
    auto released = release.get_future().share();
    bool releasedOnce = false;
    const auto releaseBlockers = [&] {
        if (!releasedOnce) {
            release.set_value();
            releasedOnce = true;
        }
    };
    const auto cleanup = qScopeGuard([&] {
        if (auto* target = App::GetApplication().getDocument(documentName.c_str())) {
            owner.cancelDocument(*target);
        }
        for (const auto& name : blockerNames) {
            if (auto* doc = App::GetApplication().getDocument(name.c_str())) {
                owner.cancelDocument(*doc);
            }
        }
        releaseBlockers();
        for (auto& task : tasks) {
            if (task.valid()) {
                task.wait();
            }
        }
        for (const auto& name : blockerNames) {
            closeRecoveryBlockerDocument(name);
        }
    });
    for (int i = 0; i < 2; ++i) {
        const auto name = App::GetApplication().getUniqueDocumentName("recoveryCloseCap");
        auto* doc = App::GetApplication().newDocument(name.c_str(), "cap blocker", flags);
        ASSERT_NE(doc, nullptr);
        blockerNames.push_back(doc->getName());
        blockers.push_back(doc);
        ASSERT_NE(doc->addObject("App::FeatureTest", "Target"), nullptr);
        Gui::Test::recomputeWithoutBlockingGui(*doc);
    }
    for (auto* doc : blockers) {
        std::promise<void> entered;
        auto ready = entered.get_future();
        tasks.push_back(doc->executionLane()->postToOwner([&entered, released] {
            entered.set_value();
            released.wait();
        }));
        ASSERT_EQ(ready.wait_for(5s), std::future_status::ready);
        ASSERT_TRUE(owner.schedule(*doc, {}, [](bool, std::exception_ptr) {}));
    }
    bool called = false;
    ASSERT_TRUE(owner.schedule(*document, {}, [&](bool, std::exception_ptr) { called = true; }));
    // Both dispatch slots are occupied. The third job has no lane task yet.
    auto marker = document->executionLane()->postToOwner([] {});
    ASSERT_EQ(marker.wait_for(5s), std::future_status::ready);

    bool rescued = false;
    {
        std::promise<void> closed;
        auto closedFuture = closed.get_future();
        std::thread rescue([&] {
            if (closedFuture.wait_for(2s) == std::future_status::timeout) {
                // Bound a broken close without pumping Qt: use precisely the
                // marshalled work serviced by Python's synchronous admission loop.
                App::MainThreadSignalConfig::invoke([&] {
                    if (auto* doc = App::GetApplication().getDocument(documentName.c_str())) {
                        rescued = true;
                        owner.cancelDocument(*doc);
                    }
                }, false);
            }
        });
        // An exception from the Python call must signal and join the rescue
        // thread before unwinding destroys it, and drain whatever it queued.
        const auto stopRescue = qScopeGuard([&] {
            closed.set_value();
            rescue.join();
            App::MainThreadSignalConfig::serviceMarshalledTasks(0ms);
        });
        const std::string script = qEnvironmentVariableIsSet(kForceRecoveryCloseRaise)
            ? "import time\ntime.sleep(2.5)\nraise RuntimeError('forced recovery close failure')"
            : "import FreeCAD\nFreeCAD.closeDocument('" + documentName + "')";
        {
            Base::PyGILStateLocker gil;
            Base::Interpreter().runString(script.c_str());
        }
    }
    EXPECT_FALSE(rescued) << "Python close needed rescue: queued recovery never cancelled";
    EXPECT_EQ(App::GetApplication().getDocument(documentName.c_str()), nullptr);
    document = nullptr; guiDocument = nullptr; object = nullptr;
    QCoreApplication::processEvents();
    EXPECT_FALSE(called);
}

TEST_F(AutoSaverRecoveryTest, RecoveryOwnerPythonCloseFailureReportsAndRunsNextTest)
{
    QTemporaryDir childHome;
    ASSERT_TRUE(childHome.isValid());
    QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
    for (const auto& key : env.keys()) {
        if (key.startsWith(QStringLiteral("GTEST_"))) {
            env.remove(key);
        }
    }
    env.insert(QString::fromLatin1(kForceRecoveryCloseRaise), QStringLiteral("1"));
    env.insert(QStringLiteral("FREECAD_USER_HOME"), childHome.path());
    env.insert(QStringLiteral("HOME"), childHome.path());
    env.insert(QStringLiteral("TMPDIR"), childHome.path());
    env.insert(QStringLiteral("XDG_CONFIG_HOME"), childHome.filePath(QStringLiteral("config")));
    env.insert(QStringLiteral("XDG_DATA_HOME"), childHome.filePath(QStringLiteral("data")));
    const auto failedTest = QStringLiteral(
        "AutoSaverRecoveryTest.RecoveryOwnerPythonCloseCancelsUndispatchedThirdWrite");
    const auto nextTest = QStringLiteral(
        "AutoSaverRecoveryTest.RejectedCloseDuringRecoveryKeepsAutosaveSchedulable");
    QProcess child;
    child.setProcessEnvironment(env);
    child.setProcessChannelMode(QProcess::MergedChannels);
    child.start(QCoreApplication::applicationFilePath(), {
        QStringLiteral("--gtest_filter=") + failedTest + QLatin1Char(':') + nextTest,
        QStringLiteral("--gtest_color=no"),
        QStringLiteral("--gtest_repeat=1"),
    });
    ASSERT_TRUE(child.waitForStarted(30000)) << child.errorString().toStdString();
    if (!child.waitForFinished(
        static_cast<int>(tests::scaledTimeout(std::chrono::seconds(120)).count()))) {
        child.kill();
        child.waitForFinished(10000);
        const auto partial = child.readAll();
        FAIL() << "Python close failure child timed out\n" << partial.constData();
    }
    const auto output = child.readAll();
    EXPECT_EQ(child.exitStatus(), QProcess::NormalExit) << output.constData();
    EXPECT_EQ(child.exitCode(), 1) << output.constData();
    EXPECT_TRUE(output.contains(QByteArray("[  FAILED  ] ") + failedTest.toUtf8()))
        << output.constData();
    EXPECT_TRUE(output.contains(QByteArray("[       OK ] ") + nextTest.toUtf8()))
        << output.constData();
    EXPECT_TRUE(output.contains("[  PASSED  ] 1 test.")) << output.constData();
}

TEST_F(AutoSaverRecoveryTest, BlockerCleanupDrainsActiveOwnerDispatchAfterCancellation)
{
    using namespace std::chrono_literals;
    Gui::RecoveryWriteExecutor owner;
    App::DocumentInitFlags flags;
    flags.createView = false;
    const auto blockerName =
        App::GetApplication().getUniqueDocumentName("recoveryCleanupActiveDispatch");
    auto* blocker = App::GetApplication().newDocument(blockerName.c_str(), "blocker", flags);
    ASSERT_NE(blocker, nullptr);
    ASSERT_NE(blocker->addObject("App::FeatureTest", "Target"), nullptr);
    Gui::Test::recomputeWithoutBlockingGui(*blocker);

    auto blockerLane = blocker->executionLane()->shared_from_this();
    auto entered = std::make_shared<std::promise<void>>();
    auto enteredFuture = entered->get_future();
    std::promise<void> release;
    auto released = release.get_future().share();
    bool releasedOnce = false;
    const auto releaseDispatch = [&] {
        if (!releasedOnce) {
            release.set_value();
            releasedOnce = true;
        }
    };
    auto activeDispatch = blockerLane->postToOwner([entered, released] {
        entered->set_value();
        released.wait();
    });
    const auto safetyCleanup = qScopeGuard([&] {
        owner.shutdown(0ms);
        releaseDispatch();
        if (activeDispatch.valid()) {
            activeDispatch.wait();
        }
        if (auto* leaked = App::GetApplication().getDocument(blockerName.c_str())) {
            if (auto* lane = leaked->executionLane()) {
                const auto barrier = lane->postToOwner([] {});
                processEventsUntil([&] {
                    return barrier.wait_for(0s) == std::future_status::ready;
                });
            }
            App::GetApplication().closeDocument(blockerName.c_str());
            QCoreApplication::processEvents(QEventLoop::AllEvents);
        }
    });
    QObject timerScope;

    ASSERT_EQ(enteredFuture.wait_for(5s), std::future_status::ready);
    ASSERT_TRUE(owner.schedule(*blocker, {}, [](bool, std::exception_ptr) {}));
    ASSERT_FALSE(blockerLane->isIdle());

    // Cancelling clears the recovery owner-work flag while the active owner
    // dispatch (and the queued cancelled recovery dispatch behind it) remain in
    // flight. isIdle() now reports true even though close is still refused.
    ASSERT_TRUE(owner.cancelDocument(*blocker));
    ASSERT_TRUE(blockerLane->isIdle());
    ASSERT_FALSE(blockerLane->permitsApplicationClose());

    // Release the active owner dispatch only after cleanup pumps events past
    // the initial isIdle() check.
    auto armRelease = std::make_shared<std::function<void(int)>>();
    std::weak_ptr<std::function<void(int)>> weakArmRelease = armRelease;
    *armRelease = [weakArmRelease, &timerScope, &releaseDispatch](int remainingPumps) {
        if (remainingPumps <= 0) {
            QTimer::singleShot(25, &timerScope, [&releaseDispatch] {
                releaseDispatch();
            });
            return;
        }
        QTimer::singleShot(0, &timerScope, [weakArmRelease, remainingPumps] {
            if (const auto next = weakArmRelease.lock()) {
                (*next)(remainingPumps - 1);
            }
        });
    };
    (*armRelease)(2);

    closeRecoveryBlockerDocument(blockerName);

    const auto openDocs = App::GetApplication().getDocuments();
    const bool blockerStillOpen = std::any_of(
        openDocs.begin(), openDocs.end(),
        [&](const App::Document* doc) { return doc && blockerName == doc->getName(); });
    EXPECT_FALSE(blockerStillOpen)
        << "blocker document remained in App.getDocuments() after cleanup";
    EXPECT_EQ(App::GetApplication().getDocument(blockerName.c_str()), nullptr);
    EXPECT_EQ(activeDispatch.wait_for(0s), std::future_status::ready);
}

TEST_F(AutoSaverRecoveryTest, BlockerCleanupReportsRefusedBlockerClose)
{
    App::DocumentInitFlags flags;
    flags.createView = false;
    const auto blockerName =
        App::GetApplication().getUniqueDocumentName("recoveryCleanupRefusedClose");
    auto* blocker = App::GetApplication().newDocument(blockerName.c_str(), "blocker", flags);
    ASSERT_NE(blocker, nullptr);

    auto gate = App::propertyLinkLifetimeGate(blocker->collaborationService()).lock();
    ASSERT_TRUE(gate);
    std::shared_ptr<void> pin = App::propertyLinkPinLifetimeGate(gate);
    ASSERT_TRUE(pin);
    const auto safetyCleanup = qScopeGuard([&] {
        pin.reset();
        if (App::GetApplication().getDocument(blockerName.c_str())) {
            App::GetApplication().closeDocument(blockerName.c_str());
            QCoreApplication::processEvents(QEventLoop::AllEvents);
        }
    });

    ::testing::TestPartResultArray failures;
    {
        ::testing::ScopedFakeTestPartResultReporter reporter(
            ::testing::ScopedFakeTestPartResultReporter::INTERCEPT_ONLY_CURRENT_THREAD,
            &failures);
        closeRecoveryBlockerDocument(blockerName);
    }
    EXPECT_GT(failures.size(), 0)
        << "refused closeDocument on a live blocker must fail cleanup instead of being ignored";
    EXPECT_EQ(App::GetApplication().getDocument(blockerName.c_str()), blocker);

    pin.reset();
    closeRecoveryBlockerDocument(blockerName);
    EXPECT_EQ(App::GetApplication().getDocument(blockerName.c_str()), nullptr);
}

TEST_F(AutoSaverRecoveryTest, RejectedCloseDuringRecoveryKeepsAutosaveSchedulable)
{
    int writes = 0;
    bool completed = false;
    auto outcomeConnection = document->signalSaveOutcome().connect(
        [&](const App::Document&, const App::DocumentSaveOutcome& outcome) {
            if (outcome.intent == App::DocumentSaveIntent::Recovery && outcome.fileWritten) {
                completed = true;
            }
        });
    auto connection = document->signalSaveDocument.connect([&](Base::Writer&) {
        if (++writes == 1) {
            // Executing IO owns its lifecycle pin and recovery flag. Close
            // must be refused, but dropping completion must not strand autosave.
            EXPECT_FALSE(Gui::submitDocumentClose(*document, /*allowApplicationClose=*/false));
        }
    });
    const auto disconnect = qScopeGuard([&] {
        connection.disconnect();
        outcomeConnection.disconnect();
    });
    Gui::AutoSaver::instance()->flushPendingSave(QString::fromStdString(documentName));
    ASSERT_TRUE(processEventsUntil([&] {
        return writes == 1 && document->executionLane()->isIdle()
            && QFileInfo::exists(metadataPath());
    }));
    ASSERT_EQ(App::GetApplication().getDocument(documentName.c_str()), document);
    EXPECT_FALSE(completed);
    // No new edit: the cancelled attempt's original dirty work must survive.
    removeRecoveryOutputs();
    EXPECT_TRUE(processEventsUntil([&] {
        // A later timer pass may precede executor retirement; keep retrying
        // as a real autosave timer would until the cancelled job is retired.
        if (writes == 1 && document->executionLane()->isIdle()) {
            Gui::AutoSaver::instance()->flushPendingSave(QString::fromStdString(documentName));
        }
        return completed && writes == 2 && document->executionLane()->isIdle()
            && QFileInfo::exists(metadataPath());
    }));
    EXPECT_EQ(writes, 2);
    EXPECT_EQ(validateProjectArchive(archivePath()), ProjectValidationResult::Ok);
    EXPECT_FALSE(Gui::Test::beginAutoSaveAttempt(*document));
}

TEST_F(AutoSaverRecoveryTest, RecoveryOwnerShutdownDuringSerializationDoesNotWaitForGuiCallback)
{
    using namespace std::chrono_literals;
    auto owner = std::make_unique<Gui::RecoveryWriteExecutor>();
    auto lane = document->executionLane()->shared_from_this();
    bool serializing = false, called = false;
    auto connection = document->signalSaveDocument.connect([&](Base::Writer&) {
        // The writer is now inside IO, waiting for this marshalled GUI signal.
        // Shutdown must return even though the writer cannot retire until this
        // callback returns; its own pin must still refuse recursive close.
        serializing = true;
        const auto start = std::chrono::steady_clock::now();
        EXPECT_FALSE(owner->shutdown(20ms));
        EXPECT_LT(std::chrono::steady_clock::now() - start, 500ms);
        owner.reset();
        EXPECT_FALSE(App::GetApplication().closeDocument(documentName.c_str()));
    });
    const auto disconnect = qScopeGuard([&] { connection.disconnect(); });
    ASSERT_TRUE(owner->schedule(*document, {}, [&](bool, std::exception_ptr) { called = true; }));
    ASSERT_TRUE(processEventsUntil([&] {
        return serializing && lane->isIdle() && QFileInfo::exists(metadataPath());
    }));
    EXPECT_TRUE(QFileInfo::exists(archivePath()));
    QCoreApplication::processEvents();
    EXPECT_FALSE(called);
}

namespace
{

struct CompletionDestructorHook
{
    std::function<void()> onDestroy;
    ~CompletionDestructorHook()
    {
        if (onDestroy) {
            onDestroy();
        }
    }
};

}  // namespace

TEST_F(AutoSaverRecoveryTest, RecoveryOwnerCancelUndispatchedDetachesBeforeCompletionDestructor)
{
    using namespace std::chrono_literals;

    Gui::RecoveryWriteExecutor owner(nullptr, 1);
    App::DocumentInitFlags flags;
    flags.createView = false;
    const auto blockerName = App::GetApplication().getUniqueDocumentName("recoveryCancelBlocker");
    const auto siblingName = App::GetApplication().getUniqueDocumentName("recoveryCancelSibling");
    auto* blockerDoc = App::GetApplication().newDocument(blockerName.c_str(), "blocker", flags);
    auto* siblingDoc = App::GetApplication().newDocument(siblingName.c_str(), "sibling", flags);
    ASSERT_NE(blockerDoc, nullptr);
    ASSERT_NE(siblingDoc, nullptr);
    blockerDoc->addObject("App::FeatureTest", "Target");
    siblingDoc->addObject("App::FeatureTest", "Target");
    Gui::Test::recomputeWithoutBlockingGui(*blockerDoc);
    Gui::Test::recomputeWithoutBlockingGui(*siblingDoc);

    auto blockerLane = blockerDoc->executionLane()->shared_from_this();
    std::promise<void> entered, release;
    auto enteredFuture = entered.get_future();
    auto released = release.get_future();
    bool releasedOnce = false;
    auto blockerTask = blockerLane->postToOwner([&] {
        entered.set_value();
        released.wait();
    });
    const auto cleanup = qScopeGuard([&] {
        owner.shutdown(0ms);
        if (!releasedOnce) {
            release.set_value();
            releasedOnce = true;
        }
        blockerTask.wait();
        if (auto* target = App::GetApplication().getDocument(documentName.c_str())) {
            if (auto* targetLane = target->executionLane()) {
                EXPECT_TRUE(waitForLaneCloseAdmission(targetLane->shared_from_this()));
            }
        }
        closeRecoveryBlockerDocument(siblingName);
        closeRecoveryBlockerDocument(blockerName);
    });

    ASSERT_EQ(enteredFuture.wait_for(5s), std::future_status::ready);
    ASSERT_TRUE(owner.schedule(*blockerDoc, {}, [](bool, std::exception_ptr) {}));

    bool originalCalled = false;
    bool siblingCalled = false;
    bool replacementCompleted = false;
    bool armed = false;
    bool dtorRan = false;
    bool dtorSawCloseAdmissionActive = true;
    bool reentrantCancelSame = true;
    bool reentrantCancelSibling = false;
    bool reentrantScheduleSame = false;
    bool siblingDtorRan = false;
    bool siblingSawCloseAdmissionActive = true;

    auto docHook = std::make_shared<CompletionDestructorHook>(CompletionDestructorHook {[&] {
        if (!armed) {
            return;
        }
        dtorRan = true;
        dtorSawCloseAdmissionActive = document->collaborationService().closeAdmissionActive();
        reentrantCancelSame = owner.cancelDocument(*document);
        reentrantCancelSibling = owner.cancelDocument(*siblingDoc);
        reentrantScheduleSame = owner.schedule(*document, {}, [&](bool, std::exception_ptr) {
            replacementCompleted = true;
        });
    }});
    std::weak_ptr<CompletionDestructorHook> docHookRef = docHook;
    ASSERT_TRUE(owner.schedule(
        *document,
        {},
        [hook = std::move(docHook), &originalCalled](bool, std::exception_ptr) {
            originalCalled = true;
        }));
    ASSERT_EQ(docHookRef.use_count(), 1);

    auto siblingHook = std::make_shared<CompletionDestructorHook>(CompletionDestructorHook {[&] {
        if (!armed) {
            return;
        }
        siblingDtorRan = true;
        siblingSawCloseAdmissionActive = siblingDoc->collaborationService().closeAdmissionActive();
    }});
    std::weak_ptr<CompletionDestructorHook> siblingHookRef = siblingHook;
    ASSERT_TRUE(owner.schedule(
        *siblingDoc,
        {},
        [hook = std::move(siblingHook), &siblingCalled](bool, std::exception_ptr) {
            siblingCalled = true;
        }));
    ASSERT_EQ(siblingHookRef.use_count(), 1);

    // Confirm neither queued job was dispatched while the single slot is busy.
    ASSERT_EQ(
        document->executionLane()->postToOwner([] {}).wait_for(5s),
        std::future_status::ready);
    ASSERT_EQ(
        siblingDoc->executionLane()->postToOwner([] {}).wait_for(5s),
        std::future_status::ready);

    armed = true;
    EXPECT_TRUE(owner.cancelDocument(*document));
    EXPECT_TRUE(dtorRan);
    EXPECT_FALSE(dtorSawCloseAdmissionActive);
    EXPECT_FALSE(reentrantCancelSame);
    EXPECT_TRUE(reentrantCancelSibling);
    EXPECT_TRUE(siblingDtorRan);
    EXPECT_FALSE(siblingSawCloseAdmissionActive);
    EXPECT_TRUE(reentrantScheduleSame);

    release.set_value();
    releasedOnce = true;
    blockerTask.wait();
    ASSERT_TRUE(processEventsUntil([&] { return replacementCompleted; }));
    EXPECT_FALSE(originalCalled);
    EXPECT_FALSE(siblingCalled);
    EXPECT_TRUE(QFileInfo::exists(archivePath()));
}

TEST_F(AutoSaverRecoveryTest, RecoveryOwnerCancelRunningDetachesPinAndPreservesReservation)
{
    using namespace std::chrono_literals;

    Gui::RecoveryWriteExecutor owner(nullptr, 1);
    App::DocumentInitFlags flags;
    flags.createView = false;
    const auto secondName = App::GetApplication().getUniqueDocumentName("recoveryCancelSecond");
    auto* secondDoc = App::GetApplication().newDocument(secondName.c_str(), "second", flags);
    ASSERT_NE(secondDoc, nullptr);
    secondDoc->addObject("App::FeatureTest", "Target");
    Gui::Test::recomputeWithoutBlockingGui(*secondDoc);
    const auto secondArchive = QDir(QString::fromUtf8(secondDoc->TransientDir.getValue()))
                                   .filePath(QStringLiteral("fc_recovery_file.fcstd"));

    auto lane = document->executionLane()->shared_from_this();
    std::promise<void> entered, release;
    auto enteredFuture = entered.get_future();
    auto released = release.get_future();
    bool releasedOnce = false;
    auto blocker = lane->postToOwner([&] {
        entered.set_value();
        released.wait();
    });
    const auto cleanup = qScopeGuard([&] {
        owner.shutdown(0ms);
        if (!releasedOnce) {
            release.set_value();
            releasedOnce = true;
        }
        blocker.wait();
        EXPECT_TRUE(waitForLaneCloseAdmission(lane));
        closeRecoveryBlockerDocument(secondName);
    });

    ASSERT_EQ(enteredFuture.wait_for(5s), std::future_status::ready);

    bool originalCalled = false;
    bool secondCompleted = false;
    bool armed = false;
    bool dtorRan = false;
    bool dtorSawCloseAdmissionActive = true;
    bool dtorSawLaneIdle = false;
    bool reentrantScheduleSame = true;
    bool reentrantScheduleSecond = false;

    auto hook = std::make_shared<CompletionDestructorHook>(CompletionDestructorHook {[&] {
        if (!armed) {
            return;
        }
        dtorRan = true;
        dtorSawCloseAdmissionActive = document->collaborationService().closeAdmissionActive();
        dtorSawLaneIdle = lane->isIdle();
        reentrantScheduleSame = owner.schedule(*document, {}, [](bool, std::exception_ptr) {});
        reentrantScheduleSecond = owner.schedule(*secondDoc, {}, [&](bool, std::exception_ptr) {
            secondCompleted = true;
        });
    }});
    std::weak_ptr<CompletionDestructorHook> hookRef = hook;
    ASSERT_TRUE(owner.schedule(
        *document,
        {},
        [hook = std::move(hook), &originalCalled](bool, std::exception_ptr) {
            originalCalled = true;
        }));
    ASSERT_EQ(hookRef.use_count(), 1);

    armed = true;
    EXPECT_TRUE(owner.cancelDocument(*document));
    EXPECT_TRUE(dtorRan);
    EXPECT_FALSE(dtorSawCloseAdmissionActive);
    EXPECT_TRUE(dtorSawLaneIdle);
    EXPECT_FALSE(reentrantScheduleSame)
        << "cancelling a dispatched write must preserve its running-job reservation";
    EXPECT_TRUE(reentrantScheduleSecond);

    // FIFO lane barrier on secondDoc proves the single concurrency slot stayed
    // reserved by document's cancelled dispatched task until it retires.
    ASSERT_EQ(
        secondDoc->executionLane()->postToOwner([] {}).wait_for(5s),
        std::future_status::ready);
    EXPECT_FALSE(QFileInfo::exists(secondArchive));
    EXPECT_FALSE(secondCompleted);

    release.set_value();
    releasedOnce = true;
    blocker.wait();
    ASSERT_TRUE(processEventsUntil([&] { return secondCompleted; }));
    EXPECT_FALSE(originalCalled);
    EXPECT_TRUE(QFileInfo::exists(secondArchive));
}

TEST_F(AutoSaverRecoveryTest, RecoveryOwnerCancelReentrantShutdownAndDestroyIsSafe)
{
    using namespace std::chrono_literals;

    // Case 1: running job cancelled with completedOnly=false; destructor invokes
    // shutdown(0ms) (verifying running-job reservation is still tracked) and destroys owner.
    {
        auto owner = std::make_unique<Gui::RecoveryWriteExecutor>();
        auto lane = document->executionLane()->shared_from_this();
        std::promise<void> entered, release;
        auto enteredFuture = entered.get_future();
        auto released = release.get_future();
        bool releasedOnce = false;
        auto blocker = lane->postToOwner([&] {
            entered.set_value();
            released.wait();
        });
        const auto cleanup = qScopeGuard([&] {
            if (owner) {
                owner->shutdown(0ms);
            }
            if (!releasedOnce) {
                release.set_value();
                releasedOnce = true;
            }
            blocker.wait();
            EXPECT_TRUE(waitForLaneCloseAdmission(lane));
        });
        ASSERT_EQ(enteredFuture.wait_for(5s), std::future_status::ready);

        bool armed = false;
        bool dtorRan = false;
        bool dtorSawCloseAdmissionActive = true;
        bool reentrantShutdownDrained = true;
        bool acceptingAfterShutdown = true;

        auto hook = std::make_shared<CompletionDestructorHook>(CompletionDestructorHook {[&] {
            if (!armed) {
                return;
            }
            dtorRan = true;
            dtorSawCloseAdmissionActive = document->collaborationService().closeAdmissionActive();
            reentrantShutdownDrained = owner->shutdown(0ms);
            acceptingAfterShutdown = owner->isAccepting();
            owner.reset();
        }});
        std::weak_ptr<CompletionDestructorHook> hookRef = hook;
        ASSERT_TRUE(owner->schedule(
            *document,
            {},
            [hook = std::move(hook)](bool, std::exception_ptr) {}));
        ASSERT_EQ(hookRef.use_count(), 1);

        armed = true;
        EXPECT_TRUE(owner->cancelDocument(*document));
        EXPECT_TRUE(dtorRan);
        EXPECT_FALSE(dtorSawCloseAdmissionActive);
        EXPECT_FALSE(reentrantShutdownDrained);
        EXPECT_FALSE(acceptingAfterShutdown);
        EXPECT_EQ(owner, nullptr);
    }

    // Case 2: ready job cancelled with completedOnly=true; destructor sees pin
    // detached before running and can safely shut down and destroy the owner.
    {
        auto owner = std::make_unique<Gui::RecoveryWriteExecutor>();
        auto lane = document->executionLane()->shared_from_this();
        bool armed = false;
        bool dtorRan = false;
        bool dtorSawCloseAdmissionActive = true;
        bool reentrantShutdownDrained = false;

        auto hook = std::make_shared<CompletionDestructorHook>(CompletionDestructorHook {[&] {
            if (!armed) {
                return;
            }
            dtorRan = true;
            dtorSawCloseAdmissionActive = document->collaborationService().closeAdmissionActive();
            reentrantShutdownDrained = owner->shutdown(0ms);
            owner.reset();
        }});
        std::weak_ptr<CompletionDestructorHook> hookRef = hook;
        ASSERT_TRUE(owner->schedule(
            *document,
            {},
            [hook = std::move(hook)](bool, std::exception_ptr) {}));
        ASSERT_EQ(hookRef.use_count(), 1);

        auto barrier = lane->postToOwner([] {});
        const auto deadline = std::chrono::steady_clock::now() + 5s;
        while ((barrier.wait_for(0ms) != std::future_status::ready || !lane->isIdle())
               && std::chrono::steady_clock::now() < deadline) {
            App::MainThreadSignalConfig::serviceMarshalledTasks(2ms);
        }
        ASSERT_EQ(barrier.wait_for(0ms), std::future_status::ready);
        ASSERT_TRUE(lane->isIdle());
        ASSERT_TRUE(document->collaborationService().closeAdmissionActive());

        armed = true;
        EXPECT_TRUE(owner->cancelDocument(*document, /*completedOnly=*/true));
        EXPECT_TRUE(dtorRan);
        EXPECT_FALSE(dtorSawCloseAdmissionActive);
        EXPECT_TRUE(reentrantShutdownDrained);
        EXPECT_EQ(owner, nullptr);
    }

    // Case 3: undispatched job cancelled while another slot is busy; destructor
    // can safely destroy the owner after state detachment.
    {
        auto owner = std::make_unique<Gui::RecoveryWriteExecutor>(nullptr, 1);
        App::DocumentInitFlags flags;
        flags.createView = false;
        const auto blockerName =
            App::GetApplication().getUniqueDocumentName("recoveryCancelDestroyBlocker");
        auto* blockerDoc =
            App::GetApplication().newDocument(blockerName.c_str(), "blocker", flags);
        ASSERT_NE(blockerDoc, nullptr);
        blockerDoc->addObject("App::FeatureTest", "Target");
        Gui::Test::recomputeWithoutBlockingGui(*blockerDoc);

        auto blockerLane = blockerDoc->executionLane()->shared_from_this();
        std::promise<void> entered, release;
        auto enteredFuture = entered.get_future();
        auto released = release.get_future();
        bool releasedOnce = false;
        auto blockerTask = blockerLane->postToOwner([&] {
            entered.set_value();
            released.wait();
        });
        const auto cleanup = qScopeGuard([&] {
            if (owner) {
                owner->shutdown(0ms);
            }
            if (!releasedOnce) {
                release.set_value();
                releasedOnce = true;
            }
            blockerTask.wait();
            closeRecoveryBlockerDocument(blockerName);
        });
        ASSERT_EQ(enteredFuture.wait_for(5s), std::future_status::ready);
        ASSERT_TRUE(owner->schedule(*blockerDoc, {}, [](bool, std::exception_ptr) {}));

        bool armed = false;
        bool dtorRan = false;
        bool dtorSawCloseAdmissionActive = true;
        auto hook = std::make_shared<CompletionDestructorHook>(CompletionDestructorHook {[&] {
            if (!armed) {
                return;
            }
            dtorRan = true;
            dtorSawCloseAdmissionActive = document->collaborationService().closeAdmissionActive();
            owner.reset();
        }});
        std::weak_ptr<CompletionDestructorHook> hookRef = hook;
        ASSERT_TRUE(owner->schedule(
            *document,
            {},
            [hook = std::move(hook)](bool, std::exception_ptr) {}));
        ASSERT_EQ(hookRef.use_count(), 1);

        ASSERT_EQ(
            document->executionLane()->postToOwner([] {}).wait_for(5s),
            std::future_status::ready);

        armed = true;
        EXPECT_TRUE(owner->cancelDocument(*document));
        EXPECT_TRUE(dtorRan);
        EXPECT_FALSE(dtorSawCloseAdmissionActive);
        EXPECT_EQ(owner, nullptr);
    }
}

TEST_F(AutoSaverRecoveryTest, RecoveryOwnerShutdownDetachesStateAndWaitsBeforeCompletionDestructors)
{
    using namespace std::chrono_literals;

    auto owner = std::make_unique<Gui::RecoveryWriteExecutor>(nullptr, 1);
    App::DocumentInitFlags flags;
    flags.createView = false;
    const auto secondName = App::GetApplication().getUniqueDocumentName("recoveryShutdownSecond");
    auto* secondDoc = App::GetApplication().newDocument(secondName.c_str(), "second", flags);
    ASSERT_NE(secondDoc, nullptr);
    secondDoc->addObject("App::FeatureTest", "Target");
    Gui::Test::recomputeWithoutBlockingGui(*secondDoc);

    auto lane = document->executionLane()->shared_from_this();
    std::promise<void> entered, release;
    auto enteredFuture = entered.get_future();
    auto released = release.get_future();
    bool releasedOnce = false;
    auto blocker = lane->postToOwner([&] {
        entered.set_value();
        released.wait();
    });
    const auto cleanup = qScopeGuard([&] {
        if (owner) {
            owner->shutdown(0ms);
        }
        if (!releasedOnce) {
            release.set_value();
            releasedOnce = true;
        }
        blocker.wait();
        EXPECT_TRUE(waitForLaneCloseAdmission(lane));
        closeRecoveryBlockerDocument(secondName);
    });

    ASSERT_EQ(enteredFuture.wait_for(5s), std::future_status::ready);

    bool firstCalled = false;
    bool secondCalled = false;
    bool armed = false;
    int dtorCount = 0;
    std::chrono::steady_clock::time_point minDeadline {};
    bool allDtorsAfterWait = true;
    bool allDtorsSawNotAccepting = true;
    bool allDtorsSawPinsDetached = true;
    bool allDtorsSawJobsDetached = true;
    bool allDtorsRejectedSchedule = true;
    bool reentrantShutdownDrained = false;
    std::chrono::milliseconds reentrantShutdownElapsed {1000};

    auto inspectOnDestroy = [&] {
        if (!armed) {
            return;
        }
        ++dtorCount;
        if (std::chrono::steady_clock::now() < minDeadline) {
            allDtorsAfterWait = false;
        }
        if (owner->isAccepting()) {
            allDtorsSawNotAccepting = false;
        }
        if (document->collaborationService().closeAdmissionActive()
            || secondDoc->collaborationService().closeAdmissionActive()) {
            allDtorsSawPinsDetached = false;
        }
        if (owner->cancelDocument(*document) || owner->cancelDocument(*secondDoc)) {
            allDtorsSawJobsDetached = false;
        }
        if (owner->schedule(*secondDoc, {}, [](bool, std::exception_ptr) {})) {
            allDtorsRejectedSchedule = false;
        }
        if (dtorCount == 1) {
            const auto start = std::chrono::steady_clock::now();
            reentrantShutdownDrained = owner->shutdown(500ms);
            reentrantShutdownElapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - start);
        }
        if (dtorCount == 2) {
            owner.reset();
        }
    };

    auto firstHook = std::make_shared<CompletionDestructorHook>(
        CompletionDestructorHook {inspectOnDestroy});
    std::weak_ptr<CompletionDestructorHook> firstHookRef = firstHook;
    ASSERT_TRUE(owner->schedule(
        *document,
        {},
        [hook = std::move(firstHook), &firstCalled](bool, std::exception_ptr) {
            firstCalled = true;
        }));
    ASSERT_EQ(firstHookRef.use_count(), 1);

    auto secondHook = std::make_shared<CompletionDestructorHook>(
        CompletionDestructorHook {inspectOnDestroy});
    std::weak_ptr<CompletionDestructorHook> secondHookRef = secondHook;
    ASSERT_TRUE(owner->schedule(
        *secondDoc,
        {},
        [hook = std::move(secondHook), &secondCalled](bool, std::exception_ptr) {
            secondCalled = true;
        }));
    ASSERT_EQ(secondHookRef.use_count(), 1);

    // Ensure secondDoc remained undispatched behind document's occupied slot.
    ASSERT_EQ(
        secondDoc->executionLane()->postToOwner([] {}).wait_for(5s),
        std::future_status::ready);

    armed = true;
    constexpr auto kBudget = 30ms;
    minDeadline = std::chrono::steady_clock::now() + kBudget;
    EXPECT_FALSE(owner->shutdown(kBudget));
    EXPECT_EQ(dtorCount, 2);
    EXPECT_TRUE(allDtorsAfterWait);
    EXPECT_TRUE(allDtorsSawNotAccepting);
    EXPECT_TRUE(allDtorsSawPinsDetached);
    EXPECT_TRUE(allDtorsSawJobsDetached);
    EXPECT_TRUE(allDtorsRejectedSchedule);
    EXPECT_TRUE(reentrantShutdownDrained);
    EXPECT_LT(reentrantShutdownElapsed, 250ms);
    EXPECT_EQ(owner, nullptr);

    release.set_value();
    releasedOnce = true;
    blocker.wait();
    ASSERT_TRUE(processEventsUntil([&] { return lane->isIdle(); }));
    QCoreApplication::processEvents();
    EXPECT_FALSE(firstCalled);
    EXPECT_FALSE(secondCalled);
}

TEST_F(RecoveryGuiTest, RestoreWithoutGuiDocumentRetriesRefusedViewFit)
{
    using namespace std::chrono_literals;
    QTemporaryDir temporary;
    ASSERT_TRUE(temporary.isValid());

    App::DocumentInitFlags sourceFlags;
    sourceFlags.createView = false;
    const std::string sourceName =
        App::GetApplication().getUniqueDocumentName("restoreFitSource");
    auto* source = App::GetApplication().newDocument(
        sourceName.c_str(), "restore fit source", sourceFlags);
    ASSERT_NE(source, nullptr);
    const auto closeSource = qScopeGuard([&] {
        if (App::GetApplication().getDocument(sourceName.c_str())) {
            App::GetApplication().closeDocument(sourceName.c_str());
            QApplication::processEvents();
        }
    });

    Base::Interpreter().runString("import Part");
    ASSERT_NE(source->addObject("Part::Box", "VisibleBox"), nullptr);
    Base::Interpreter().runString(("import FreeCAD\n"
                                   "box = FreeCAD.getDocument('"
                                   + sourceName
                                   + "').getObject('VisibleBox')\n"
                                     "box.Length = 25\n"
                                     "box.Width = 20\n"
                                     "box.Height = 15\n"
                                     "box.Placement.Base = FreeCAD.Vector(80, 35, 45)\n"
                                     "box.Visibility = True\n"
                                     "box.ViewObject.Visibility = True\n"
                                     "del box\n")
                                      .c_str());
    Gui::Test::recomputeWithoutBlockingGui(*source);
    const QString sourcePath = temporary.filePath(QStringLiteral("with_gui_document.FCStd"));
    ASSERT_EQ(Gui::Test::saveAsWithOutcomeWithoutBlockingGui(
                  *source, sourcePath.toUtf8().constData())
                  .disposition,
              App::DocumentSaveDisposition::Written);
    const QString targetPath = temporary.filePath(QStringLiteral("without_gui_document.FCStd"));
    ASSERT_TRUE(writeProjectWithoutGuiDocument(sourcePath, targetPath));
    ASSERT_TRUE(App::GetApplication().closeDocument(sourceName.c_str()));
    QApplication::processEvents();

    App::DocumentInitFlags openFlags;
    App::Document* restored = nullptr;
    {
        // On a slow computer the progress bar handles events between the steps of
        // openDocument, and then the view is fitted before the lane is busy. The steps
        // inside an enclosing operation do not handle events.
        Base::SequencerLauncher enclosing("Open the restore fit document", 1);
        restored = App::GetApplication().openDocument(targetPath.toUtf8().constData(), openFlags);
    }
    ASSERT_NE(restored, nullptr);
    const std::string restoredName = restored->getName();
    const auto closeRestored = qScopeGuard([&] {
        if (App::GetApplication().getDocument(restoredName.c_str())) {
            App::GetApplication().closeDocument(restoredName.c_str());
            QApplication::processEvents();
        }
    });
    auto* guiDocument = Gui::Application::Instance->getDocument(restored);
    ASSERT_NE(guiDocument, nullptr);
    Gui::View3DInventor* view = nullptr;
    for (auto* mdiView : guiDocument->getMDIViews()) {
        if ((view = dynamic_cast<Gui::View3DInventor*>(mdiView))) {
            break;
        }
    }
    ASSERT_NE(view, nullptr);
    auto* viewer = view->getViewer();
    ASSERT_NE(viewer, nullptr);
    auto* camera = viewer->getSoRenderManager()->getCamera();
    ASSERT_NE(camera, nullptr);

    auto* lane = restored->executionLane();
    ASSERT_NE(lane, nullptr);
    auto idle = lane->postToOwnerWhenIdle([] {});
    ASSERT_EQ(idle.wait_for(tests::scaledTimeout(10s)), std::future_status::ready);
    idle.get();

    struct Gate
    {
        std::mutex mutex;
        std::condition_variable changed;
        bool entered {false};
        bool released {false};
    } gate;
    auto busyWork = lane->postToOwner([&] {
        lane->beginRecoverySnapshotOwnerWork();
        const auto endWork = qScopeGuard([&] { lane->endRecoverySnapshotOwnerWork(); });
        std::unique_lock lock(gate.mutex);
        gate.entered = true;
        gate.changed.notify_all();
        gate.changed.wait_for(lock, tests::scaledTimeout(10s), [&] {
            return gate.released;
        });
    });
    const auto cleanupBusy = qScopeGuard([&] {
        {
            std::lock_guard lock(gate.mutex);
            gate.released = true;
        }
        gate.changed.notify_all();
        busyWork.wait_for(tests::scaledTimeout(10s));
    });

    bool entered = false;
    {
        std::unique_lock lock(gate.mutex);
        entered = gate.changed.wait_for(lock, tests::scaledTimeout(5s), [&] {
            return gate.entered;
        });
    }
    ASSERT_TRUE(entered) << "document lane did not become busy";

    QEventLoop markerLoop;
    QTimer markerDeadline;
    markerDeadline.setSingleShot(true);
    QObject::connect(&markerDeadline, &QTimer::timeout, &markerLoop, &QEventLoop::quit);
    bool marked = false;
    QTimer::singleShot(0, qApp, [&] {
        marked = true;
        markerLoop.quit();
    });
    markerDeadline.start(tests::scaledTimeout(5s));
    markerLoop.exec();
    markerDeadline.stop();
    ASSERT_TRUE(marked) << "restore refresh callback did not run";

    const SbVec3f busyPosition = camera->position.getValue();
    EXPECT_LE(std::abs(busyPosition[0]) + std::abs(busyPosition[1])
                  + std::abs(busyPosition[2]),
              10.0F)
        << "restore fit ran while live presentation was refused";

    struct FitState
    {
        QEventLoop* loop {nullptr};
        bool cameraFitted {false};
    } fitState;
    QEventLoop fitLoop;
    fitState.loop = &fitLoop;
    SoNodeSensor sensor(
        [](void* data, SoSensor* sender) {
            auto* state = static_cast<FitState*>(data);
            auto* node = static_cast<SoNodeSensor*>(sender)->getAttachedNode();
            auto* changedCamera = dynamic_cast<SoCamera*>(node);
            if (!changedCamera) {
                return;
            }
            const SbVec3f position = changedCamera->position.getValue();
            if (std::abs(position[0]) + std::abs(position[1])
                    + std::abs(position[2])
                > 10.0F) {
                state->cameraFitted = true;
                if (state->loop && state->loop->isRunning()) {
                    state->loop->quit();
                }
            }
        },
        &fitState);
    sensor.setPriority(0);
    sensor.attach(camera);

    QTimer fitDeadline;
    fitDeadline.setSingleShot(true);
    QObject::connect(&fitDeadline, &QTimer::timeout, &fitLoop, &QEventLoop::quit);
    fitDeadline.start(tests::scaledTimeout(5s));
    {
        std::lock_guard lock(gate.mutex);
        gate.released = true;
    }
    gate.changed.notify_all();
    if (!fitState.cameraFitted) {
        fitLoop.exec();
    }
    fitDeadline.stop();
    fitState.loop = nullptr;
    sensor.detach();

    ASSERT_EQ(busyWork.wait_for(tests::scaledTimeout(10s)), std::future_status::ready);
    EXPECT_TRUE(fitState.cameraFitted) << view->getCamera();
}

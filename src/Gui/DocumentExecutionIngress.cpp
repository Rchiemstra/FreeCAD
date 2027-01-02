// SPDX-License-Identifier: LGPL-2.1-or-later

#include "DocumentExecutionIngress.h"
#include "DocumentSaveFailureMessage.h"

#include "Application.h"
#include "AutoSaver.h"
#include "RecoveryWriteExecutor.h"
#include "Document.h"
#include "MainWindow.h"
#include "ProgressBar.h"
#include "Utilities.h"

#include <App/Application.h>
#include <App/DocumentCommandHandle.h>
#include <App/Document.h>
#include <App/DocumentExecutionLane.h>
#include <App/DocumentWouldBlock.h>
#include <App/Property.h>
#include <App/PropertyStandard.h>
#include <App/PropertyUnits.h>
#include <App/RecoverySnapshot.h>
#include <App/MutationClassification.h>
#include <App/RecoveryAdmission.h>
#include <Base/Console.h>
#include <Base/Exception.h>
#include <Base/PyObjectBase.h>

#include <QAbstractButton>
#include <QApplication>
#include <QHBoxLayout>
#include <QLabel>
#include <QMessageBox>
#include <QPointer>
#include <QProgressBar>
#include <QStatusBar>
#include <QTimer>
#include <QScopeGuard>

#include <algorithm>
#include <chrono>
#include <map>
#include <memory>
#include <sstream>
#include <string>
#include <utility>

using namespace std::chrono_literals;

FC_LOG_LEVEL_INIT("Gui", true, true)

namespace Gui
{
namespace
{

DocumentRecomputeSubmitRequest makeRecomputeRequestFromObjects(
    const App::Document& document,
    const std::vector<App::DocumentObject*>& objects,
    const bool force,
    const int options)
{
    DocumentRecomputeSubmitRequest request;
    request.force = force;
    request.options = options;
    request.featureIds.reserve(objects.size());
    for (auto* object : objects) {
        if (object && object->isAttachedToDocument() && object->getDocument() == &document) {
            request.featureIds.emplace_back(object->getNameInDocument());
        }
    }
    return request;
}

std::string buildRecomputeCoalescingKey(const DocumentRecomputeSubmitRequest& request)
{
    std::string key;
    key += request.force ? "force;" : "normal;";
    key += "options=" + std::to_string(request.options) + ";";
    if (!request.featureIds.empty()) {
        key += "features=";
        auto featureIds = request.featureIds;
        std::sort(featureIds.begin(), featureIds.end());
        for (const auto& featureId : featureIds) {
            key += featureId + ";";
        }
    }
    return key;
}

// The normal Sequencer takes control of input. A document command runs on
// its owner thread, so its status indicator must leave the GUI interactive.
class DocumentCommandProgress final: public QWidget
{
public:
    explicit DocumentCommandProgress(QStatusBar* status)
        : QWidget(status)
        , layout(this)
        , label(QCoreApplication::translate("Gui::DocumentExecutionIngress", "Updating model…"), this)
        , bar(this)
    {
        layout.setContentsMargins(0, 0, 0, 0);
        layout.addWidget(&label);
        bar.setObjectName(QStringLiteral("documentCommandProgress"));
        bar.setAccessibleName(label.text());
        bar.setFixedWidth(120);
        bar.setRange(0, 0);
        layout.addWidget(&bar);
        status->addPermanentWidget(this);
    }

    void updateProgress(const App::DocumentCommandSnapshot& snapshot)
    {
        // Edits can include an inline recompute with no feature count. Pulse
        // until there is an actual fraction to report, including finalization.
        if (snapshot.recompute && snapshot.recompute->totalFeatures
            && !snapshot.recompute->terminal()) {
            const int percent = qRound(100.0 * snapshot.progress);
            if (bar.maximum() != 100 || bar.value() != percent) {
                // Leave painting to the next event turn during viewport resize.
                bar.setUpdatesEnabled(false);
                bar.setRange(0, 100);
                bar.setValue(percent);
                bar.setUpdatesEnabled(true);
            }
        }
        else if (bar.maximum() != 0) {
            bar.setRange(0, 0);
        }
    }

private:
    QHBoxLayout layout;
    QLabel label;
    QProgressBar bar;
};

QStatusBar* commandStatusBar(const App::DocumentCommandHandle& command)
{
    auto* window = MainWindow::getInstance();
    auto* active = App::GetApplication().getActiveDocument();
    if (!window || !active || active->executionHandle().identity() != command.document()) {
        return nullptr;
    }
    auto* status = window->statusBar();
    // Respect the user's progress preference and give the blocking sequencer priority.
    auto* sequencer = status->findChild<ProgressBar*>();
    if (sequencer && (!sequencer->isUserEnabled() || !sequencer->isHidden())) {
        return nullptr;
    }
    return status;
}

void scheduleDocumentCommandStatusRefresh(
    App::DocumentCommandHandle command,
    QPointer<DocumentCommandProgress> progress = {},
    int delay = 100,
    std::function<void()> onTerminal = {}
)
{
    // Do not flash the indicator for fast edits. Share the existing completion
    // check and observe copied state only, without advancing the command.
    scheduleGuiSingleShot(delay, [command, progress, onTerminal = std::move(onTerminal)]() mutable {
        const auto snapshot = command.status();
        if (snapshot.terminal()) {
            if (progress) {
                progress->hide();
                progress->deleteLater();
            }
            if (snapshot.state == App::DocumentCommandState::Failed) {
                Base::Console().error(
                    "Document {} {}: {}\n",
                    App::documentCommandKindName(snapshot.kind),
                    App::documentCommandStateName(snapshot.state),
                    snapshot.diagnostic.empty() ? "no diagnostic was provided"
                                                : snapshot.diagnostic.c_str());
            }
            if (onTerminal) {
                onTerminal();
            }
            return;
        }

        if (auto* status = commandStatusBar(command)) {
            // Identical recompute requests may share the same running command.
            if (!progress && !status->findChild<QProgressBar*>(
                    QStringLiteral("documentCommandProgress"))) {
                progress = new DocumentCommandProgress(status);
            }
            if (progress) {
                progress->updateProgress(snapshot);
                progress->show();
            }
        }
        else if (progress) {
            progress->hide();
            progress->deleteLater();
            progress = nullptr;
        }
        scheduleDocumentCommandStatusRefresh(command, progress, 50, std::move(onTerminal));
    });
}

QString blockedReasonMessage(
    App::Document& document,
    const App::DocumentCommandSubmitOutcome& outcome)
{
    if (!outcome.diagnostic.empty()) {
        return QString::fromStdString(outcome.diagnostic);
    }
    const auto documentLabel = QString::fromUtf8(document.getName());
    switch (outcome.result) {
        case App::DocumentCommandSubmitResult::Busy:
            return QCoreApplication::translate(
                "Gui::DocumentExecutionIngress",
                "Document '%1' is busy executing model work. Try again when the active "
                "operation finishes.")
                .arg(documentLabel);
        case App::DocumentCommandSubmitResult::Closed:
            return QCoreApplication::translate(
                "Gui::DocumentExecutionIngress",
                "Document '%1' is closed.")
                .arg(documentLabel);
        case App::DocumentCommandSubmitResult::Conflict:
            return QCoreApplication::translate(
                "Gui::DocumentExecutionIngress",
                "Document '%1' identity conflict; reopen the document and retry.")
                .arg(documentLabel);
        case App::DocumentCommandSubmitResult::Unsupported:
            return QCoreApplication::translate(
                "Gui::DocumentExecutionIngress",
                "Recompute is not supported for document '%1' on this path.")
                .arg(documentLabel);
        case App::DocumentCommandSubmitResult::Accepted:
            break;
    }

    if (!outcome.diagnostic.empty()) {
        return QString::fromStdString(outcome.diagnostic);
    }
    return QCoreApplication::translate(
        "Gui::DocumentExecutionIngress",
        "Document '%1' rejected the recompute request (%2).")
        .arg(documentLabel)
        .arg(QString::fromUtf8(
            App::documentCommandSubmitResultName(outcome.result)));
}

template<typename Property>
void copyNumericConstraints(Property& staged, const App::Property& schema)
{
    const auto* limits = static_cast<const Property&>(schema).getConstraints();
    if (!limits) {
        staged.setConstraints(nullptr);
        return;
    }

    // The source property may own its constraints.
    auto* copy = new typename Property::Constraints(*limits);
    copy->setDeletable(true);
    staged.setConstraints(copy);
}
}  // namespace

App::DocumentCommand makeDocumentRecomputeCommand(
    App::Document& document,
    const DocumentRecomputeSubmitRequest& request)
{
    App::DocumentCommand command;
    command.kind = App::DocumentCommandKind::Recompute;
    command.document = document.executionHandle().identity();
    command.recompute = App::DocumentCommandRecomputePayload {};
    command.recompute->coalescingKey = buildRecomputeCoalescingKey(request);
    command.recompute->force = request.force;
    command.recompute->options = request.options;
    command.recompute->featureIds = request.featureIds;
    // Public GUI/App facade recomputes declare snapshot-based foreign reads.
    command.recompute->declaresCrossDocumentSnapshots = true;
    return command;
}

App::DocumentCommand makeDocumentSaveAsCommand(
    App::Document& document,
    std::string targetPath,
    const bool overwrite,
    std::string expectedDestinationSha256)
{
    App::DocumentCommand command;
    command.kind = App::DocumentCommandKind::Save;
    command.document = document.executionHandle().identity();
    command.save = App::DocumentCommandSavePayload {};
    command.save->targetPath = std::move(targetPath);
    command.save->overwrite = overwrite;
    command.save->expectedDestinationSha256 = std::move(expectedDestinationSha256);
    command.save->saveAs = true;
    return command;
}

App::DocumentCommandSubmitOutcome submitDocumentSaveAs(
    App::Document& document,
    std::string targetPath,
    const bool overwrite,
    std::string expectedDestinationSha256)
{
    return document.executionHandle().trySubmit(makeDocumentSaveAsCommand(
        document, std::move(targetPath), overwrite, std::move(expectedDestinationSha256)));
}

App::DocumentCommand makeDocumentKindCommand(
    App::Document& document,
    const App::DocumentCommandKind kind,
    const int steps,
    const bool grouped)
{
    App::DocumentCommand command;
    command.kind = kind;
    command.document = document.executionHandle().identity();
    if (kind == App::DocumentCommandKind::Undo || kind == App::DocumentCommandKind::Redo) {
        command.transaction = App::DocumentCommandTransactionPayload {};
        command.transaction->steps = steps > 0 ? steps : 1;
        command.transaction->grouped = grouped;
    }
    return command;
}

App::DocumentCommandSubmitOutcome submitDocumentKindCommand(
    App::Document& document,
    const App::DocumentCommandKind kind,
    const int steps,
    const bool grouped)
{
    return document.executionHandle().trySubmit(makeDocumentKindCommand(document, kind, steps, grouped));
}

App::DocumentCommand makeDocumentPropertyEditCommand(
    App::Document& document,
    std::vector<App::DocumentCommandPropertyValue> propertyValues)
{
    App::DocumentCommand command;
    command.kind = App::DocumentCommandKind::Edit;
    command.document = document.executionHandle().identity();
    command.edit = App::DocumentCommandEditPayload {};
    command.edit->operationId = "gui.property-editor";
    command.edit->provenance = "Gui::PropertyItem::setPropertyValue";
    command.edit->propertyValues = std::move(propertyValues);
    return command;
}

std::optional<std::string> copyPropertyValueFromPythonRhs(
    const App::Property& schema,
    const std::string& pythonRhs)
{
    if (pythonRhs.empty()) {
        return std::nullopt;
    }

    std::unique_ptr<App::Property> staged(
        static_cast<App::Property*>(schema.getTypeId().createInstance()));
    if (!staged) {
        return std::nullopt;
    }
    // Validate the new value against the edited property's settings.
    if (staged->isDerivedFrom<App::PropertyEnumeration>()) {
        staged->Paste(schema);
    }
    else if (auto* quantity = freecad_cast<App::PropertyQuantity*>(staged.get())) {
        quantity->setUnit(static_cast<const App::PropertyQuantity&>(schema).getUnit());
        if (auto* constrained = freecad_cast<App::PropertyQuantityConstraint*>(quantity)) {
            constrained->setConstraints(
                static_cast<const App::PropertyQuantityConstraint&>(schema).getConstraints());
        }
    }
    else if (auto* integer = freecad_cast<App::PropertyIntegerConstraint*>(staged.get())) {
        copyNumericConstraints(*integer, schema);
    }
    else if (auto* floating = freecad_cast<App::PropertyFloatConstraint*>(staged.get())) {
        copyNumericConstraints(*floating, schema);
    }

    try {
        Base::PyGILStateLocker gil;
        std::string code = "__freecad_property_editor_rhs = ";
        code += pythonRhs;
        Base::Interpreter().runString(code.c_str());
        Py::Module mainModule(PyImport_AddModule("__main__"));
        Py::Dict mainDict(mainModule.getDict());
        Py::Object rhs = mainDict.getItem("__freecad_property_editor_rhs");
        staged->setPyObject(rhs.ptr());
    }
    catch (const Base::Exception& exception) {
        FC_ERR("Failed to copy property value for lane edit: " << exception.what());
        return std::nullopt;
    }
    catch (const std::exception& exception) {
        FC_ERR("Failed to copy property value for lane edit: " << exception.what());
        return std::nullopt;
    }
    catch (...) {
        FC_ERR("Failed to copy property value for lane edit: unknown exception");
        return std::nullopt;
    }

    std::ostringstream stream(std::ios::out | std::ios::binary);
    staged->dumpToStream(stream, 1);
    return stream.str();
}

App::DocumentCommandSubmitOutcome submitDocumentPropertyEdit(
    App::Document& document,
    std::vector<App::DocumentCommandPropertyValue> propertyValues,
    std::string transactionLabel,
    const bool recomputeAfterEdit)
{
    if (propertyValues.empty()) {
        App::DocumentCommandSubmitOutcome outcome;
        outcome.result = App::DocumentCommandSubmitResult::Unsupported;
        outcome.diagnostic = "property edit command has no values";
        return outcome;
    }

    auto command = makeDocumentPropertyEditCommand(document, std::move(propertyValues));
    command.edit->transactionLabel = std::move(transactionLabel);
    command.edit->recomputeAfterEdit = recomputeAfterEdit;
    const auto outcome = document.executionHandle().trySubmit(std::move(command));
    if (outcome.accepted() && outcome.commandId != 0) {
        scheduleDocumentCommandStatusRefresh(
            App::DocumentCommandHandle(outcome.commandId, document.executionHandle().identity()));
    }
    return outcome;
}

namespace
{

Gui::Document* findGuiDocumentByName(const char* appDocumentName)
{
    if (!appDocumentName || appDocumentName[0] == '\0') {
        return nullptr;
    }
    auto* appDocument = App::GetApplication().getDocument(appDocumentName);
    if (!appDocument) {
        return nullptr;
    }
    return Application::Instance->getDocument(appDocument);
}

}  // namespace

void reportGroupedUndoRedoUnsupported(App::Document& document, const bool undo)
{
    App::DocumentCommandSubmitOutcome outcome;
    outcome.result = App::DocumentCommandSubmitResult::Unsupported;
    outcome.diagnostic = undo
        ? "grouped undo across linked documents is not supported on the execution lane"
        : "grouped redo across linked documents is not supported on the execution lane";
    reportDocumentCommandSubmitBlocked(document, outcome);
}

void scheduleUndoRedoCommandCompletion(
    const char* appDocumentName,
    App::DocumentRevisionIdentityBinding documentIdentity,
    App::DocumentCommandId commandId,
    const App::DocumentCommandKind kind,
    std::shared_ptr<UndoRedoCompletionAnchor> anchor)
{
    auto commandHandle = std::make_shared<App::DocumentCommandHandle>(commandId, documentIdentity);
    const std::string documentName = appDocumentName ? appDocumentName : std::string {};
    scheduleGuiSingleShot(
        50,
        [documentName,
         documentIdentity,
         commandId,
         kind,
         anchor = std::move(anchor),
         commandHandle = std::move(commandHandle)]() mutable {
            if (anchor && !anchor->active.load(std::memory_order_acquire)) {
                return;
            }
            const auto snapshot = commandHandle->status();
            if (!snapshot.terminal()) {
                scheduleUndoRedoCommandCompletion(
                    documentName.c_str(),
                    documentIdentity,
                    commandId,
                    kind,
                    std::move(anchor));
                return;
            }
            if (anchor && !anchor->active.load(std::memory_order_acquire)) {
                return;
            }
            if (snapshot.state == App::DocumentCommandState::Failed) {
                FC_ERR("Document "
                       << App::documentCommandKindName(kind) << " "
                       << App::documentCommandStateName(snapshot.state) << ": "
                       << (snapshot.diagnostic.empty() ? "no diagnostic was provided"
                                                       : snapshot.diagnostic));
            }
            if (anchor
                && anchor->inFlightCommandId.load(std::memory_order_acquire) != commandId) {
                return;
            }
            if (auto* guiDocument = findGuiDocumentByName(documentName.c_str())) {
                guiDocument->finishExecutionLaneUndoRedo(kind, snapshot.state, commandId);
            }
        });
}

namespace
{

void resumePendingClose(Gui::Document* guiDocument,
                        Gui::Document::PendingLaneCloseKind kind,
                        bool discardUnsaved)
{
    if (!guiDocument || kind == Gui::Document::PendingLaneCloseKind::None) {
        return;
    }
    if (kind == Gui::Document::PendingLaneCloseKind::Document) {
        guiDocument->reissueDocumentClose();
        return;
    }
    if (discardUnsaved) {
        guiDocument->markSkipSaveOnClose();
    }
    if (auto* window = getMainWindow()) {
        if (window->deferCloseResume()) {
            return;
        }
        if (kind == Gui::Document::PendingLaneCloseKind::AllDocuments) {
            window->resumeCloseAllDocuments();
        }
        else {
            window->close();
        }
    }
}

}  // namespace

QString documentSaveFailureMessage(
    const QString& documentName,
    const App::DocumentSaveOutcome* outcome,
    bool pendingClose
)
{
    const bool changedOnDisk = outcome && outcome->errorCode == "DESTINATION_CHANGED";
    if (changedOnDisk) {
        const auto message
            = QCoreApplication::translate(
                  "Gui::DocumentExecutionIngress",
                  "Save of document '%1' was cancelled because the file changed on disk. "
                  "Use Save As to preserve both versions."
            )
                  .arg(documentName);
        return pendingClose ? message + QLatin1Char(' ')
                + QCoreApplication::translate("Gui::DocumentExecutionIngress", "Close without saving?")
                            : message;
    }
    const auto message = pendingClose
        ? QCoreApplication::translate(
              "Gui::DocumentExecutionIngress",
              "Failed to save document '%1'. Close without saving?"
          )
        : QCoreApplication::translate("Gui::DocumentExecutionIngress", "Save of document '%1' failed.");
    return message.arg(documentName);
}

void scheduleSaveCommandCompletion(
    const char* appDocumentName,
    App::DocumentRevisionIdentityBinding documentIdentity,
    App::DocumentCommandId commandId)
{
    auto commandHandle = std::make_shared<App::DocumentCommandHandle>(commandId, documentIdentity);
    const std::string documentName = appDocumentName ? appDocumentName : std::string {};
    scheduleGuiSingleShot(
        50,
        [documentName, documentIdentity, commandId, commandHandle = std::move(commandHandle)]() mutable {
            const auto snapshot = commandHandle->status();
            // A watchdog Stalled observation is not terminal. Keep waiting and
            // retain the pending close intent until the terminal outcome arrives.
            const auto action = saveCommandCompletionAction(snapshot);
            if (action == SaveCommandCompletionAction::Wait) {
                scheduleSaveCommandCompletion(
                    documentName.c_str(), documentIdentity, commandId);
                return;
            }
            auto* guiDocument = findGuiDocumentByName(documentName.c_str());
            const auto pendingKind = guiDocument ? guiDocument->consumePendingLaneClose()
                                                 : Gui::Document::PendingLaneCloseKind::None;
            if (action == SaveCommandCompletionAction::Failed) {
                const auto saveOutcome = commandHandle->saveOutcome();
                FC_ERR("Document Save "
                       << App::documentCommandStateName(snapshot.state) << ": "
                       << (snapshot.diagnostic.empty() ? "no diagnostic was provided"
                                                       : snapshot.diagnostic));
                if (auto* window = getMainWindow()) {
                    window->showMessage(
                        documentSaveFailureMessage(
                            QString::fromStdString(documentName),
                            saveOutcome.get(),
                            false
                        ),
                        5000
                    );
                }
                // Pending close was already cleared. Offer discard of this document
                // only, or of the application close, matching what was requested.
                if (pendingKind != Gui::Document::PendingLaneCloseKind::None) {
                    const QString text = documentSaveFailureMessage(
                        QString::fromStdString(documentName),
                        saveOutcome.get(),
                        true
                    );
                    QMessageBox box(
                        QMessageBox::Warning,
                        QCoreApplication::translate(
                            "Gui::DocumentExecutionIngress",
                            "Save failed"),
                        text,
                        QMessageBox::Discard | QMessageBox::Cancel,
                        getMainWindow());
                    box.setDefaultButton(QMessageBox::Cancel);
                    box.setEscapeButton(QMessageBox::Cancel);
                    if (auto* discard = box.button(QMessageBox::Discard)) {
                        discard->setText(QCoreApplication::translate(
                            "Gui::DocumentExecutionIngress",
                            "Close Without Saving"));
                    }
                    if (box.exec() == QMessageBox::Discard) {
                        resumePendingClose(guiDocument, pendingKind, /*discardUnsaved=*/true);
                    }
                }
                return;
            }
            if (guiDocument) {
                guiDocument->finishExecutionLaneSave(snapshot.state);
                if (pendingKind != Gui::Document::PendingLaneCloseKind::None) {
                    resumePendingClose(guiDocument, pendingKind, /*discardUnsaved=*/false);
                    return;
                }
            }
            if (auto* window = getMainWindow()) {
                window->showMessage(
                    QCoreApplication::translate(
                        "Gui::DocumentExecutionIngress",
                        "Document '%1' saved.")
                        .arg(QString::fromStdString(documentName)),
                    3000);
            }
        });
}

bool scheduleRecoverySnapshotWrite(
    App::Document& document,
    const App::RecoverySnapshotSaveOptions& options,
    std::function<void(bool written, std::exception_ptr failure)> onFinished)
{
    return AutoSaver::instance()->recoveryWrites().schedule(document, options, std::move(onFinished));
}

bool submitDocumentSave(App::Document& document)
{
    const auto outcome = submitDocumentKindCommand(document, App::DocumentCommandKind::Save);
    if (outcome.accepted()) {
        scheduleSaveCommandCompletion(
            document.getName(),
            document.executionHandle().identity(),
            outcome.commandId);
        reportDocumentSaveAdmitted(document);
        // Admission is not completion — callers must not claim the write finished.
        return false;
    }
    reportDocumentCommandSubmitBlocked(document, outcome);
    return false;
}

void reportDocumentCommandSubmitBlocked(
    App::Document& document,
    const App::DocumentCommandSubmitOutcome& outcome,
    const bool quiet)
{
    if (outcome.result == App::DocumentCommandSubmitResult::Accepted) {
        return;
    }

    const auto message = blockedReasonMessage(document, outcome);
    if (auto* window = getMainWindow()) {
        window->showMessage(message, 5000);
    }
    if (quiet) {
        Base::Console().warning("{}\n", message.toUtf8().constData());
    }
    else {
        Base::Console().message("{}\n", message.toUtf8().constData());
    }
}

void reportDocumentSaveDeferred(App::Document& document)
{
    const auto message = QCoreApplication::translate(
        "Gui::DocumentExecutionIngress",
        "Save of document '%1' was deferred because a recompute is still running.")
        .arg(QString::fromUtf8(document.getName()));
    if (auto* window = getMainWindow()) {
        window->showMessage(message, 5000);
    }
    Base::Console().message("{}\n", message.toUtf8().constData());
}

void reportDocumentSaveAdmitted(App::Document& document)
{
    const auto message = QCoreApplication::translate(
        "Gui::DocumentExecutionIngress",
        "Save of document '%1' was admitted and is in progress.")
        .arg(QString::fromUtf8(document.getName()));
    if (auto* window = getMainWindow()) {
        window->showMessage(message, 5000);
    }
    Base::Console().message("{}\n", message.toUtf8().constData());
}

bool offerSkipStalledDocument(Gui::Document& guiDocument)
{
    const auto choice = QMessageBox::question(
        getMainWindow(),
        QCoreApplication::translate("Gui::DocumentExecutionIngress", "Document execution stalled"),
        QCoreApplication::translate(
            "Gui::DocumentExecutionIngress",
            "%1\n\n"
            "Unsaved work in this stalled document may be lost if you "
            "skip it now. Every other open document will still receive "
            "a normal save prompt.\n\n"
            "Skip this document and close everything else normally?")
            .arg(QString::fromUtf8(App::DocumentExecutionClosePolicy::unresponsiveLaneGuidance())),
        QMessageBox::Yes | QMessageBox::No,
        QMessageBox::No);
    if (choice != QMessageBox::Yes) {
        return false;
    }
    guiDocument.markSkipSaveOnClose();
    guiDocument.consumePendingLaneClose();
    return true;
}

bool submitDocumentClose(App::Document& document, const bool allowApplicationClose)
{
    // Close exclusion and an active property frame refuse close before recovery
    // cancellation or native close. Cancellation drops a queued write
    // and its completion callback; a running mutation may have just accepted it.
    if (document.isCloseExcluded() || document.propertyMutationFrameActive()) {
        return false;
    }
    if (App::DocumentWouldBlock::isGuiThread()) {
        if (document.executionLane() && !document.isClosable()) {
            return false;
        }
        AutoSaver::instance()->cancelRecoveryWrite(document);
    }
    if (!App::DocumentWouldBlock::isGuiThread() || !document.executionLane()) {
        return App::GetApplication().closeDocument(&document);
    }
    const auto outcome =
        submitDocumentKindCommand(document, App::DocumentCommandKind::Close);
    if (!outcome.accepted()) {
        reportDocumentCommandSubmitBlocked(document, outcome);
        // Never terminate the lane thread. When the watchdog has marked the
        // lane Stalled, the user can skip this document. Automatic orphan
        // cleanup must not pop a modal or start an application close (H3).
        const auto* lane = document.executionLane();
        const bool stalled = lane && lane->isWatchdogStalled();
        const auto action =
            App::DocumentExecutionClosePolicy::recommendedActionWhileLaneBusy(stalled);
        if (action
            == App::DocumentExecutionClosePolicy::UnresponsiveLaneAction::RequestProcessExit) {
            if (!allowApplicationClose) {
                Base::Console().warning(
                    "Document '{}' execution is stalled; automatic cleanup will not "
                    "close the application.\n",
                    document.getName());
                return false;
            }
            auto* guiDocument = Application::Instance->getDocument(&document);
            if (guiDocument && offerSkipStalledDocument(*guiDocument)) {
                if (auto* window = getMainWindow()) {
                    window->close();
                }
            }
        }
    }
    return outcome.accepted();
}

bool documentExecutionLaneBusy(const App::Document& document)
{
    const auto* lane = document.executionLane();
    return lane && !lane->isIdle();
}

bool anyDocumentDefersLivePresentationUpdates()
{
    if (!Application::Instance) {
        return false;
    }
    const auto documents = App::GetApplication().getDocuments();
    return std::ranges::any_of(documents, [](const App::Document* document) {
        const auto* guiDocument = Application::Instance->getDocument(document);
        return guiDocument && guiDocument->deferLivePresentationUpdates();
    });
}

bool shouldReadCommittedPresentation(const App::Document& document)
{
    auto* guiDocument = Application::Instance
        ? Application::Instance->getDocument(&document)
        : nullptr;
    if (!guiDocument) {
        return false;
    }
    if (guiDocument->presentationCache().committedSequence() == 0) {
        return false;
    }
    return documentExecutionLaneBusy(document)
        || guiDocument->prefersCommittedPresentation();
}

std::optional<std::string> committedPresentationPropertyDisplayValue(
    const App::Document& document,
    const App::DocumentObject& object,
    const char* propertyName)
{
    if (!propertyName || propertyName[0] == '\0'
        || !shouldReadCommittedPresentation(document)) {
        return std::nullopt;
    }
    auto* guiDocument = Application::Instance
        ? Application::Instance->getDocument(&document)
        : nullptr;
    if (!guiDocument) {
        return std::nullopt;
    }
    const auto presentation = guiDocument->presentationCache().snapshot();
    if (!presentation) {
        return std::nullopt;
    }
    const std::string stableIdentity = document.collaborationObjectIdentity(object);
    for (const auto& propertyValue : presentation->properties) {
        if (propertyValue.stableObjectIdentity == stableIdentity
            && propertyValue.propertyName == propertyName) {
            return propertyValue.displayValue;
        }
    }
    return std::nullopt;
}

bool prepareDocumentForImmediateSave(App::Document& document, const bool skipRecomputeIfAlreadyFlagged)
{
    if (documentExecutionLaneBusy(document)) {
        App::DocumentCommandSubmitOutcome outcome;
        outcome.result = App::DocumentCommandSubmitResult::Busy;
        outcome.diagnostic = "document execution lane is busy";
        reportDocumentCommandSubmitBlocked(document, outcome);
        return false;
    }

    if (!skipRecomputeIfAlreadyFlagged && document.mustExecute()) {
        const auto outcome = submitDocumentRecompute(document);
        if (outcome.result == App::DocumentCommandSubmitResult::Busy) {
            reportDocumentCommandSubmitBlocked(document, outcome);
            return false;
        }
        if (!outcome.accepted()) {
            reportDocumentCommandSubmitBlocked(document, outcome);
            return false;
        }
        reportDocumentSaveDeferred(document);
        return false;
    }

    return true;
}

static App::DocumentCommandSubmitOutcome submitDocumentRecomputeWithCompletion(
    App::Document& document,
    const DocumentRecomputeSubmitRequest& request,
    std::function<void()> onTerminal
)
{
    auto command = makeDocumentRecomputeCommand(document, request);
    const auto outcome = document.executionHandle().trySubmit(std::move(command));
    if (outcome.accepted() && outcome.commandId != 0) {
        scheduleDocumentCommandStatusRefresh(
            App::DocumentCommandHandle(outcome.commandId, document.executionHandle().identity()),
            {},
            100,
            std::move(onTerminal)
        );
    }
    return outcome;
}

App::DocumentCommandSubmitOutcome submitDocumentRecompute(
    App::Document& document,
    const DocumentRecomputeSubmitRequest& request
)
{
    return submitDocumentRecomputeWithCompletion(document, request, {});
}

App::DocumentCommandSubmitOutcome submitDocumentRecomputeObjects(
    App::Document& document,
    const std::vector<App::DocumentObject*>& objects,
    const bool force,
    const int options)
{
    const auto request = makeRecomputeRequestFromObjects(document, objects, force, options);
    if (!objects.empty() && request.featureIds.empty()) {
        App::DocumentCommandSubmitOutcome outcome;
        outcome.result = App::DocumentCommandSubmitResult::Unsupported;
        outcome.diagnostic = "Recompute selection contains no objects from this document";
        return outcome;
    }
    return submitDocumentRecompute(document, request);
}

bool requestDocumentRecompute(
    App::Document& document,
    const std::vector<App::DocumentObject*>& objects,
    const bool force,
    const int options,
    const bool quiet)
{
    const auto outcome =
        submitDocumentRecomputeObjects(document, objects, force, options);
    if (outcome.accepted()) {
        return true;
    }

    reportDocumentCommandSubmitBlocked(document, outcome, quiet);
    return false;
}

namespace
{

struct DocumentRecomputeGroup
{
    std::string documentName;
    App::DocumentRevisionIdentityBinding documentIdentity;
    DocumentRecomputeSubmitRequest request;
};

bool submitNextDocumentRecompute(
    std::shared_ptr<std::vector<DocumentRecomputeGroup>> groups,
    std::size_t index
)
{
    for (; index < groups->size(); ++index) {
        auto group = std::move((*groups)[index]);
        auto* guiDocument = findGuiDocumentByName(group.documentName.c_str());
        auto* document = guiDocument ? guiDocument->getDocument() : nullptr;
        if (!document || document->executionHandle().identity() != group.documentIdentity) {
            continue;
        }
        const auto outcome
            = submitDocumentRecomputeWithCompletion(*document, group.request, [groups, index]() {
                  submitNextDocumentRecompute(groups, index + 1);
              });
        if (outcome.accepted()) {
            return true;
        }
        reportDocumentCommandSubmitBlocked(*document, outcome);
    }
    return false;
}

}  // namespace

bool requestDocumentRecompute(const std::vector<App::DocumentObject*>& objects)
{
    auto groups = std::make_shared<std::vector<DocumentRecomputeGroup>>();
    std::map<std::string, std::size_t> groupByDocument;
    for (auto* object : objects) {
        if (!object || !object->isAttachedToDocument()) {
            continue;
        }
        auto* document = object->getDocument();
        const std::string documentName = document->getName();
        const auto [it, inserted] = groupByDocument.try_emplace(documentName, groups->size());
        if (inserted) {
            groups->push_back({documentName, document->executionHandle().identity(), {}});
        }
        (*groups)[it->second].request.featureIds.emplace_back(object->getNameInDocument());
    }
    if (groups->empty()) {
        return false;
    }
    return submitNextDocumentRecompute(std::move(groups), 0);
}

}  // namespace Gui

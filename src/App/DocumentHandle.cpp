// SPDX-License-Identifier: LGPL-2.1-or-later

#include "DocumentHandle.h"

#include "DocumentExecutionLane.h"
#include "private/DocumentCommandReceipt.h"

#include <utility>

namespace App
{

const char* documentCommandKindName(const DocumentCommandKind kind) noexcept
{
    switch (kind) {
        case DocumentCommandKind::Recompute:
            return "Recompute";
        case DocumentCommandKind::Edit:
            return "Edit";
        case DocumentCommandKind::Undo:
            return "Undo";
        case DocumentCommandKind::Redo:
            return "Redo";
        case DocumentCommandKind::Save:
            return "Save";
        case DocumentCommandKind::Close:
            return "Close";
    }
    return "Unknown";
}

const char* documentCommandSubmitResultName(const DocumentCommandSubmitResult result) noexcept
{
    switch (result) {
        case DocumentCommandSubmitResult::Accepted:
            return "Accepted";
        case DocumentCommandSubmitResult::Busy:
            return "Busy";
        case DocumentCommandSubmitResult::Closed:
            return "Closed";
        case DocumentCommandSubmitResult::Conflict:
            return "Conflict";
        case DocumentCommandSubmitResult::Unsupported:
            return "Unsupported";
    }
    return "Unknown";
}

const char* documentCommandStateName(const DocumentCommandState state) noexcept
{
    switch (state) {
        case DocumentCommandState::Running:
            return "Running";
        case DocumentCommandState::Cancelling:
            return "Cancelling";
        case DocumentCommandState::Completed:
            return "Completed";
        case DocumentCommandState::Failed:
            return "Failed";
        case DocumentCommandState::Cancelled:
            return "Cancelled";
        case DocumentCommandState::Stalled:
            return "Stalled";
    }
    return "Unknown";
}

DocumentCommandHandle::DocumentCommandHandle(DocumentCommandId id,
                                             DocumentRevisionIdentityBinding document)
    : _id(id)
    , _document(document)
{}

bool DocumentCommandHandle::valid() const noexcept
{
    return _id != 0 && _document.documentInstanceId != 0;
}

DocumentCommandId DocumentCommandHandle::id() const noexcept
{
    return _id;
}

DocumentRevisionIdentityBinding DocumentCommandHandle::document() const noexcept
{
    return _document;
}

DocumentCommandSnapshot DocumentCommandHandle::status() const
{
    DocumentCommandSnapshot snapshot;
    snapshot.id = _id;
    snapshot.document = _document;
    if (!valid()) {
        snapshot.state = DocumentCommandState::Failed;
        snapshot.diagnostic = "invalid command handle";
        return snapshot;
    }

    if (const auto lane = DocumentExecutionLane::find(_document.documentInstanceId)) {
        return lane->commandStatus(_id);
    }

    // M4/M9: check the process-level terminal archive so handles for completed
    // commands (e.g. Close) stay Completed instead of returning synthetic Failed.
    if (const auto archived = findTerminalCommandSnapshot(_document.documentInstanceId, _id)) {
        return *archived;
    }

    snapshot.state = DocumentCommandState::Failed;
    snapshot.diagnostic = "document execution lane is not active";
    return snapshot;
}

std::shared_ptr<const DocumentSaveOutcome> DocumentCommandHandle::saveOutcome() const
{
    return valid() ? findCommandSaveOutcome(_document.documentInstanceId, _id) : nullptr;
}

bool DocumentCommandHandle::cancel(std::string reason)
{
    if (!valid()) {
        return false;
    }

    if (const auto lane = DocumentExecutionLane::find(_document.documentInstanceId)) {
        return lane->cancelCommand(_id, std::move(reason));
    }

    return false;
}

RecomputeCommandHandle::RecomputeCommandHandle(DocumentCommandHandle command,
                                               DocumentCommandRecomputeId recomputeId)
    : _command(command)
    , _recomputeId(recomputeId)
{}

bool RecomputeCommandHandle::valid() const noexcept
{
    return _command.valid() && _recomputeId != 0;
}

const DocumentCommandHandle& RecomputeCommandHandle::command() const noexcept
{
    return _command;
}

DocumentCommandRecomputeId RecomputeCommandHandle::recomputeId() const noexcept
{
    return _recomputeId;
}

DocumentCommandSnapshot RecomputeCommandHandle::status() const
{
    return _command.status();
}

bool RecomputeCommandHandle::cancel(std::string reason)
{
    return _command.cancel(std::move(reason));
}

DocumentHandle::DocumentHandle()
    : _state(std::make_shared<State>())
{}

DocumentHandle::DocumentHandle(DocumentRevisionIdentityBinding identity)
    : _state(std::make_shared<State>())
{
    _state->identity = identity;
}

DocumentHandle::DocumentHandle(std::shared_ptr<State> state)
    : _state(std::move(state))
{}

DocumentHandle::~DocumentHandle() = default;

bool DocumentHandle::valid() const noexcept
{
    return _state && _state->identity.documentInstanceId != 0;
}

DocumentInstanceId DocumentHandle::instanceId() const noexcept
{
    return _state ? _state->identity.documentInstanceId : 0;
}

DocumentLifecycleEpoch DocumentHandle::lifecycleEpoch() const noexcept
{
    return _state ? _state->identity.lifecycleEpoch : 0;
}

DocumentRevisionIdentityBinding DocumentHandle::identity() const noexcept
{
    return _state ? _state->identity : DocumentRevisionIdentityBinding {};
}

DocumentCommandSubmitOutcome DocumentHandle::trySubmit(DocumentCommand command)
{
    return trySubmitRetained(std::move(command), nullptr);
}

DocumentCommandSubmitOutcome Internal::RetainedCommandSubmitter::submit(
    DocumentHandle& handle, DocumentCommand command,
    std::shared_ptr<DocumentCommandReceipt>& receipt)
{
    auto outcome = handle.trySubmitRetained(std::move(command), &receipt);
    if (!outcome.accepted()) {
        receipt.reset();
    }
    return outcome;
}

#if defined(FREECAD_DOCUMENTFILEWRITER_TEST_API)
DocumentCommandSubmitOutcome Internal::submitRetainedForTesting(
    DocumentHandle& handle, DocumentCommand command,
    std::shared_ptr<DocumentCommandReceipt>& receipt)
{
    return RetainedCommandSubmitter::submit(handle, std::move(command), receipt);
}
#endif

DocumentCommandSubmitOutcome DocumentHandle::trySubmitRetained(
    DocumentCommand command, std::shared_ptr<Internal::DocumentCommandReceipt>* receipt)
{
    DocumentCommandSubmitOutcome outcome;
    if (!valid()) {
        outcome.result = DocumentCommandSubmitResult::Closed;
        outcome.diagnostic = "document handle is not bound to a live document";
        return outcome;
    }

    if (command.document != identity()) {
        outcome.result = DocumentCommandSubmitResult::Conflict;
        outcome.diagnostic = "command document identity does not match handle";
        return outcome;
    }

    if (const auto lane = _state->lane.lock()) {
        return lane->trySubmitRetained(std::move(command), receipt);
    }

    outcome.result = DocumentCommandSubmitResult::Unsupported;
    outcome.diagnostic = "document execution lane is not active";
    return outcome;
}

}  // namespace App

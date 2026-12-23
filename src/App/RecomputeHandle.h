// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once

#include "DocumentRecomputeCoordinator.h"

#include <FCGlobal.h>

#include <chrono>
#include <cstdint>
#include <memory>
#include <string>

namespace App
{

class Document;
class DocumentWeakPtrT;
class RecomputeCommandHandle;

namespace Internal
{
struct CollaborationServiceLifetimeGate;
struct RetainedRecomputeFacade;
}  // namespace Internal

/**
 * Pointer-safe public observation and control handle for one document recompute.
 *
 * The handle never owns a document and becomes a terminal cancelled view when
 * the document closes. poll() and status() are observation-only on every thread.
 * wait() pumps coordinator work on the document owner thread only for direct
 * coordinator handles. Command-bound handles wait for lane retirement,
 * including presentation, without dispatching a wait onto that lane.
 */
class AppExport RecomputeHandle
{
public:
    RecomputeHandle(Document& document, DocumentRecomputeId id);
    RecomputeHandle(Document& document, RecomputeCommandHandle command);
    ~RecomputeHandle();

    RecomputeHandle(const RecomputeHandle&) = delete;
    RecomputeHandle& operator=(const RecomputeHandle&) = delete;
    RecomputeHandle(RecomputeHandle&&) = delete;
    RecomputeHandle& operator=(RecomputeHandle&&) = delete;

    [[nodiscard]] DocumentRecomputeId id() const noexcept;
    [[nodiscard]] DocumentRecomputeSnapshot status();
    [[nodiscard]] bool poll();
    [[nodiscard]] bool cancel(
        std::string reason = "recompute cancelled by caller");

    /**
     * Pump the coordinator until the plan is terminal or the timeout expires.
     *
     * The timeout bounds the number of polling rounds, not the duration of one
     * round. A plan whose snapshot reports ownerThreadFeatures > 0 runs those
     * features' execute() synchronously inside this call, and a single such
     * feature can exceed the timeout on its own. Check the snapshot before
     * relying on wait() for bounded latency.
     * For a direct coordinator handle matching an active lane command, the
     * owner thread returns its current snapshot so the command can continue.
     *
     * For a command-bound handle the lane drives execution. The timeout is
     * checked between waiting rounds, including servicing marshalled GUI tasks.
     * Waiting from the command owner or a blocking marshalled callback is refused
     * because it would prevent command completion.
     * Positive-timeout command waits are also refused during ambient property changes;
     * a zero-timeout observation remains available.
     */
    [[nodiscard]] DocumentRecomputeSnapshot wait(
        std::chrono::milliseconds timeout = std::chrono::minutes(6));

private:
    friend struct Internal::RetainedRecomputeFacade;
    [[nodiscard]] Document* document() const noexcept;
    DocumentRecomputeSnapshot closedDocumentSnapshot() const;
    void finalizeIfTerminal(Document& document,
                            const DocumentRecomputeSnapshot& snapshot);
    DocumentRecomputeSnapshot waitForCommand(std::chrono::milliseconds timeout);

    std::unique_ptr<DocumentWeakPtrT> _document;
    std::shared_ptr<Internal::CollaborationServiceLifetimeGate> _lifetimeGate;
    DocumentRecomputeId _id {0};
    std::unique_ptr<RecomputeCommandHandle> _command;
};

AppExport const char* documentRecomputeStateName(DocumentRecomputeState state) noexcept;
AppExport const char* documentRecomputeFeatureStateName(
    DocumentRecomputeFeatureState state) noexcept;

}  // namespace App

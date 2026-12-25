// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once

#include "../DocumentCommandHandle.h"

#include <memory>
#include <mutex>
#include <optional>

namespace App { class DocumentHandle; }

namespace App::Internal
{

// Private to App's Python admission path. The native handle remains a value type.
struct DocumentCommandReceipt
{
    std::mutex mutex;
    DocumentCommandRecomputeId recomputeId {0};
    std::optional<DocumentCommandSnapshot> terminal;
    std::shared_ptr<const DocumentSaveOutcome> save;
};

// Internal entry point preserves the normal DocumentHandle validation and lane pin.
struct RetainedCommandSubmitter
{
    static DocumentCommandSubmitOutcome submit(
        DocumentHandle& handle, DocumentCommand command,
        std::shared_ptr<DocumentCommandReceipt>& receipt);
};

#if defined(FREECAD_DOCUMENTFILEWRITER_TEST_API)
AppExport DocumentCommandSubmitOutcome submitRetainedForTesting(
    DocumentHandle& handle, DocumentCommand command,
    std::shared_ptr<DocumentCommandReceipt>& receipt);
AppExport void failNextReceiptBindingForTesting() noexcept;
AppExport std::size_t pendingReceiptsForTesting(DocumentInstanceId instance);
#endif

} // namespace App::Internal

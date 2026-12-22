// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once

#include <FCGlobal.h>

class QString;

namespace App
{
struct DocumentSaveOutcome;
}

namespace Gui
{
/** Build the failure message used by save completion and pending-close dialogs. */
GuiExport QString documentSaveFailureMessage(
    const QString& documentName,
    const App::DocumentSaveOutcome* outcome,
    bool pendingClose
);
}  // namespace Gui

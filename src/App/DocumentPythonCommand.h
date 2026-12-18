// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once

#include "DocumentCommandHandle.h"

#include <FCGlobal.h>

struct _object;
using PyObject = _object;

namespace App
{

AppExport PyObject* makeDocumentSaveOutcomePy(const DocumentSaveOutcome& outcome);

AppExport PyObject* makeDocumentCommandHandlePy(const DocumentCommandHandle& handle);

#if defined(FREECAD_DOCUMENTFILEWRITER_TEST_API)
namespace Internal
{
using CompatibilityWaitEntranceHook = void (*)() noexcept;
AppExport void setCompatibilityWaitEntranceHookForTesting(CompatibilityWaitEntranceHook hook) noexcept;
AppExport void setCompatibilityResultConversionFailureForTesting(bool enabled) noexcept;
}
#endif

}  // namespace App

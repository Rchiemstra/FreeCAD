// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once

#include <App/Document.h>

namespace App::Internal
{

// Test-only window onto the private recompute teardown boundary so a
// regression test can stop the teardown after it captures its document list
// and race a GUI close against that exact point.
class DocumentRecomputeTeardownTestAccess
{
public:
    static void finalizeTeardown(Document& document)
    {
        document.finalizeCollaborationRecomputeTeardown();
    }
};

}  // namespace App::Internal

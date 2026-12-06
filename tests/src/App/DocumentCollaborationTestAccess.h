// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once

#include <App/Document.h>
#include <App/private/DocumentP.h>

namespace App::Internal
{

// Shared by the concurrency and teardown tests so their existing friend has
// one definition. Production interfaces remain unchanged.
class DocumentCollaborationConcurrencyTestAccess
{
public:
    static std::recursive_mutex& commitMutex(Document& document) noexcept
    {
        return document.collaborationCommitMutex();
    }

    static DocumentP& state(Document& document) noexcept
    {
        return *document.d;
    }

    static void finalizeTeardown(Document& document)
    {
        document.finalizeCollaborationRecomputeTeardown();
    }
};

}  // namespace App::Internal

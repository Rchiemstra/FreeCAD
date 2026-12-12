// SPDX-License-Identifier: LGPL-2.1-or-later

#pragma once

#include <cstdint>
#include <memory>
#include <mutex>

#include <App/CollaborationRegistry.h>

namespace App::Internal
{

struct CollaborationServiceLifetimeGate;

// An object owns its token even when it is detached for undo. Backlinks only
// hold weak references, so capturing one needs no access to the foreign object.
struct RecomputeBacklinkTarget
{
    std::weak_ptr<CollaborationServiceLifetimeGate> lifetimeGate;
    DocumentInstanceId documentInstanceId {0};
    long objectId {0};
    std::uint64_t attachmentId {0};
};

// Protects the backlink vectors, their parallel tokens, and the token binding.
// Never dereference a document or run observers while holding this mutex.
std::mutex& recomputeBacklinkMutex() noexcept;

}  // namespace App::Internal

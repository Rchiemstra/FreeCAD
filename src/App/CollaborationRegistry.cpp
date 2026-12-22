// SPDX-License-Identifier: LGPL-2.1-or-later

#include "CollaborationRegistry.h"

#include <algorithm>
#include <atomic>
#include <limits>
#include <stdexcept>

using namespace App;

namespace
{

#if defined(FREECAD_DOCUMENTFILEWRITER_TEST_API)
std::atomic<void (*)(int)> documentRegistrationTestHook {nullptr};
#endif
std::atomic<DocumentInstanceId> nextDocumentInstanceId {1};
std::atomic<DocumentLifecycleEpoch> nextDocumentLifecycleEpoch {1};

template<typename Value>
Value allocateMonotonic(std::atomic<Value>& next, const char* exhaustedMessage)
{
    auto candidate = next.load(std::memory_order_relaxed);
    while (true) {
        if (candidate == 0 || candidate == std::numeric_limits<Value>::max()) {
            throw std::overflow_error(exhaustedMessage);
        }
        if (next.compare_exchange_weak(
                candidate,
                candidate + 1,
                std::memory_order_relaxed,
                std::memory_order_relaxed)) {
            return candidate;
        }
    }
}

}  // namespace

#if defined(FREECAD_DOCUMENTFILEWRITER_TEST_API)
void Internal::setDocumentRegistrationTestHook(void (*hook)(int)) noexcept
{
    documentRegistrationTestHook.store(hook, std::memory_order_release);
}
void Internal::invokeDocumentRegistrationTestHook(int stage)
{
    if (const auto hook = documentRegistrationTestHook.load(std::memory_order_acquire)) {
        hook(stage);
    }
}
#endif

CollaborationRegistry::CollaborationRegistry(std::size_t tombstoneCapacity)
    : _tombstoneCapacity(tombstoneCapacity)
{}

DocumentInstanceId CollaborationRegistry::allocateInstanceId()
{
    return allocateMonotonic(nextDocumentInstanceId, "document instance ID space exhausted");
}

DocumentLifecycleEpoch CollaborationRegistry::allocateLifecycleEpoch()
{
    return allocateMonotonic(nextDocumentLifecycleEpoch, "document lifecycle epoch space exhausted");
}

DocumentIdentity CollaborationRegistry::registerDocument(const Document& document)
{
    std::lock_guard<std::mutex> lock(_mutex);
    if (const auto found = _byDocument.find(&document); found != _byDocument.end()) {
        return found->second;
    }

    DocumentIdentity identity {
        allocateInstanceId(),
        allocateLifecycleEpoch(),
        DocumentLifecycleState::Live,
    };
#if defined(FREECAD_DOCUMENTFILEWRITER_TEST_API)
    Internal::invokeDocumentRegistrationTestHook(0);
#endif
    const auto entry = _byDocument.emplace(&document, identity).first;
    try {
#if defined(FREECAD_DOCUMENTFILEWRITER_TEST_API)
        Internal::invokeDocumentRegistrationTestHook(1);
#endif
        _byInstance.emplace(identity.instanceId, identity);
    }
    catch (...) {
        _byDocument.erase(entry);
        throw;
    }
    return identity;
}

void CollaborationRegistry::discardUnpublishedDocument(const Document& document) noexcept
{
    std::lock_guard<std::mutex> lock(_mutex);
    const auto found = _byDocument.find(&document);
    if (found != _byDocument.end()) {
        _byInstance.erase(found->second.instanceId);
        _byDocument.erase(found);
    }
}

std::optional<DocumentIdentity> CollaborationRegistry::identity(const Document& document) const
{
    std::lock_guard<std::mutex> lock(_mutex);
    const auto found = _byDocument.find(&document);
    if (found == _byDocument.end()) {
        return std::nullopt;
    }
    return found->second;
}

std::optional<DocumentIdentity>
CollaborationRegistry::identity(DocumentInstanceId instanceId) const
{
    std::lock_guard<std::mutex> lock(_mutex);
    const auto found = _byInstance.find(instanceId);
    if (found == _byInstance.end()) {
        return std::nullopt;
    }
    return found->second;
}

void CollaborationRegistry::updateIdentityLocked(const Document* document,
                                                 const DocumentIdentity& identity)
{
    _byDocument.at(document) = identity;
    _byInstance.at(identity.instanceId) = identity;
}

std::optional<DocumentIdentity> CollaborationRegistry::advanceEpoch(const Document& document)
{
    std::lock_guard<std::mutex> lock(_mutex);
    const auto found = _byDocument.find(&document);
    if (found == _byDocument.end() || found->second.state != DocumentLifecycleState::Live) {
        return std::nullopt;
    }

    auto advanced = found->second;
    advanced.lifecycleEpoch = allocateLifecycleEpoch();
    updateIdentityLocked(&document, advanced);
    return advanced;
}

DocumentLifecycleEpoch CollaborationRegistry::reserveLifecycleEpoch()
{
    return allocateLifecycleEpoch();
}

std::optional<DocumentIdentity> CollaborationRegistry::advanceEpoch(
    const Document& document,
    const DocumentLifecycleEpoch reservedEpoch)
{
    std::lock_guard<std::mutex> lock(_mutex);
    const auto found = _byDocument.find(&document);
    if (found == _byDocument.end() || found->second.state != DocumentLifecycleState::Live) {
        return std::nullopt;
    }

    auto advanced = found->second;
    advanced.lifecycleEpoch = reservedEpoch;
    updateIdentityLocked(&document, advanced);
    return advanced;
}

std::optional<DocumentIdentity> CollaborationRegistry::markClosing(const Document& document)
{
    std::lock_guard<std::mutex> lock(_mutex);
    const auto found = _byDocument.find(&document);
    if (found == _byDocument.end() || found->second.state != DocumentLifecycleState::Live) {
        return std::nullopt;
    }

    auto closing = found->second;
    closing.lifecycleEpoch = allocateLifecycleEpoch();
    closing.state = DocumentLifecycleState::Closing;
    updateIdentityLocked(&document, closing);
    return closing;
}

std::optional<CollaborationRegistry::PreparedDocumentClose>
CollaborationRegistry::prepareDocumentClose(const Document& document)
{
    const DocumentCloseTarget target {&document, {}};
    PreparedDocumentClose prepared;
    std::lock_guard<std::mutex> lock(_mutex);
    if (!prepareDocumentClosesLocked({&target, 1}, {&prepared, 1}, false)) {
        return std::nullopt;
    }
    return prepared;
}

std::optional<std::vector<CollaborationRegistry::PreparedDocumentClose>>
CollaborationRegistry::prepareDocumentCloses(std::span<const DocumentCloseTarget> targets)
{
    // Allocate the output before taking the registry mutex or changing state.
    std::vector<PreparedDocumentClose> prepared(targets.size());
    std::lock_guard<std::mutex> lock(_mutex);
    if (!prepareDocumentClosesLocked(targets, prepared, true)) {
        return std::nullopt;
    }
    return prepared;
}

bool CollaborationRegistry::prepareDocumentClosesLocked(
    std::span<const DocumentCloseTarget> targets,
    std::span<PreparedDocumentClose> prepared,
    bool validateExpectedIdentity)
{
    // Validate the entire input before reserving any tombstones or publishing
    // Closing. The mutex keeps identities stable through the publication below.
    for (std::size_t i = 0; i < targets.size(); ++i) {
        const auto* document = targets[i].document;
        if (!document || std::any_of(targets.begin(), targets.begin() + i,
                [document](const auto& target) { return target.document == document; })) {
            return false;
        }
        const auto found = _byDocument.find(document);
        if (found == _byDocument.end() || found->second.state != DocumentLifecycleState::Live
            || (validateExpectedIdentity && found->second != targets[i].expectedIdentity)) {
            return false;
        }
        const auto instance = _byInstance.find(found->second.instanceId);
        if (instance == _byInstance.end() || instance->second != found->second) {
            return false;
        }
        prepared[i].closingIdentity = found->second;
    }
    for (auto& record : prepared) {
        record.closingIdentity.lifecycleEpoch = allocateLifecycleEpoch();
        record.closingIdentity.state = DocumentLifecycleState::Closing;
        record.closedEpoch = allocateLifecycleEpoch();
    }

    std::size_t reserved = 0;
    try {
        if (_tombstoneCapacity != 0) {
            for (auto& record : prepared) {
#if defined(FREECAD_DOCUMENTFILEWRITER_TEST_API)
                if (const auto hook = _tombstonePreparationTestHook.load(
                        std::memory_order_acquire)) {
                    hook();
                }
#endif
                // Zero reserves storage without creating an evictable tombstone.
                _tombstoneOrder.push_back(0);
                ++reserved;
                record.tombstoneQueued = true;
            }
        }
    }
    catch (...) {
        while (reserved != 0) {
            _tombstoneOrder.pop_back();
            --reserved;
        }
        throw;
    }

    // All operations after this point are non-allocating and cannot reject.
    for (std::size_t i = 0; i < targets.size(); ++i) {
        const auto found = _byDocument.find(targets[i].document);
        const auto instance = _byInstance.find(prepared[i].closingIdentity.instanceId);
        found->second = prepared[i].closingIdentity;
        instance->second = prepared[i].closingIdentity;
    }
    return true;
}

std::optional<DocumentIdentity> CollaborationRegistry::completePreparedDocumentClose(
    const Document& document,
    const PreparedDocumentClose& prepared)
{
    std::lock_guard<std::mutex> lock(_mutex);
    const auto found = _byDocument.find(&document);
    if (found == _byDocument.end() || found->second != prepared.closingIdentity) {
        return std::nullopt;
    }
    const auto instance = _byInstance.find(prepared.closingIdentity.instanceId);
    if (instance == _byInstance.end() || instance->second != prepared.closingIdentity) {
        return std::nullopt;
    }

    auto closed = prepared.closingIdentity;
    closed.lifecycleEpoch = prepared.closedEpoch;
    closed.state = DocumentLifecycleState::Closed;
    auto reservedTombstone = _tombstoneOrder.end();
    if (prepared.tombstoneQueued) {
        reservedTombstone = std::find(_tombstoneOrder.begin(), _tombstoneOrder.end(), 0);
        if (reservedTombstone == _tombstoneOrder.end()) {
            return std::nullopt;
        }
    }

    instance->second = closed;
    _byDocument.erase(found);
    if (!prepared.tombstoneQueued) {
        _byInstance.erase(instance);
    }
    else {
        *reservedTombstone = closed.instanceId;
        evictClosedTombstonesLocked();
    }
    return closed;
}

void CollaborationRegistry::retainTombstoneLocked(const DocumentIdentity& identity)
{
    if (_tombstoneCapacity == 0) {
        _byInstance.erase(identity.instanceId);
        return;
    }

    _byInstance.at(identity.instanceId) = identity;
    _tombstoneOrder.push_back(identity.instanceId);
    evictClosedTombstonesLocked();
}

void CollaborationRegistry::evictClosedTombstonesLocked()
{
    auto retained = static_cast<std::size_t>(std::count_if(
        _tombstoneOrder.begin(), _tombstoneOrder.end(), [](const auto id) { return id != 0; }));
    while (retained > _tombstoneCapacity) {
        const auto oldestClosed = std::find_if(
            _tombstoneOrder.begin(), _tombstoneOrder.end(), [](const auto id) { return id != 0; });
        if (oldestClosed == _tombstoneOrder.end()) {
            break;
        }
        _byInstance.erase(*oldestClosed);
        _tombstoneOrder.erase(oldestClosed);
        --retained;
    }
}

std::optional<DocumentIdentity> CollaborationRegistry::closeDocument(const Document& document)
{
    std::lock_guard<std::mutex> lock(_mutex);
    const auto found = _byDocument.find(&document);
    if (found == _byDocument.end()) {
        return std::nullopt;
    }

    auto closed = found->second;
    closed.lifecycleEpoch = allocateLifecycleEpoch();
    closed.state = DocumentLifecycleState::Closed;
    if (_tombstoneCapacity != 0) {
        // Preserve the legacy direct API's strong guarantee as well: reserve
        // deque storage before erasing the live pointer or changing identity.
        _tombstoneOrder.push_back(closed.instanceId);
    }
    _byInstance.at(closed.instanceId) = closed;
    _byDocument.erase(found);
    if (_tombstoneCapacity == 0) {
        _byInstance.erase(closed.instanceId);
    }
    else {
        evictClosedTombstonesLocked();
    }
    return closed;
}

DocumentIdentityValidation CollaborationRegistry::validate(
    DocumentInstanceId instanceId,
    DocumentLifecycleEpoch lifecycleEpoch) const
{
    std::lock_guard<std::mutex> lock(_mutex);
    const auto found = _byInstance.find(instanceId);
    if (found == _byInstance.end()) {
        return DocumentIdentityValidation::UnknownInstance;
    }
    if (found->second.lifecycleEpoch != lifecycleEpoch) {
        return DocumentIdentityValidation::EpochMismatch;
    }
    if (found->second.state != DocumentLifecycleState::Live) {
        return DocumentIdentityValidation::NotLive;
    }
    return DocumentIdentityValidation::Valid;
}

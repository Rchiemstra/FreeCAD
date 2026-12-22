// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once

#include <FCGlobal.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <mutex>
#include <optional>
#include <span>
#include <vector>
#include <unordered_map>

namespace App
{

class Document;
class Application;

namespace Internal
{
class CollaborationRegistryTestAccess;
#if defined(FREECAD_DOCUMENTFILEWRITER_TEST_API)
AppExport void setDocumentRegistrationTestHook(void (*hook)(int)) noexcept;
AppExport void invokeDocumentRegistrationTestHook(int stage);
#endif
}

using DocumentInstanceId = std::uint64_t;
using DocumentLifecycleEpoch = std::uint64_t;

enum class DocumentLifecycleState
{
    Live,
    Closing,
    Closed
};

struct AppExport DocumentIdentity
{
    DocumentInstanceId instanceId {0};
    DocumentLifecycleEpoch lifecycleEpoch {0};
    DocumentLifecycleState state {DocumentLifecycleState::Closed};
};

constexpr bool operator==(const DocumentIdentity& left, const DocumentIdentity& right) noexcept
{
    return left.instanceId == right.instanceId && left.lifecycleEpoch == right.lifecycleEpoch
        && left.state == right.state;
}

constexpr bool operator!=(const DocumentIdentity& left, const DocumentIdentity& right) noexcept
{
    return !(left == right);
}

enum class DocumentIdentityValidation
{
    Valid,
    UnknownInstance,
    EpochMismatch,
    NotLive
};

/**
 * Tracks process-local document identities and lifecycle epochs.
 *
 * Closed documents remain addressable by instance ID for a bounded period so
 * prepared work can distinguish a closed document from an unknown one. Raw
 * document pointers are never retained after close, which prevents a reused
 * address from reviving the previous identity.
 */
class AppExport CollaborationRegistry
{
public:
    static constexpr std::size_t DefaultTombstoneCapacity = 1024;

    explicit CollaborationRegistry(std::size_t tombstoneCapacity = DefaultTombstoneCapacity);

    CollaborationRegistry(const CollaborationRegistry&) = delete;
    CollaborationRegistry& operator=(const CollaborationRegistry&) = delete;

    [[nodiscard]] DocumentIdentity registerDocument(const Document& document);

    [[nodiscard]] std::optional<DocumentIdentity> identity(const Document& document) const;
    [[nodiscard]] std::optional<DocumentIdentity> identity(DocumentInstanceId instanceId) const;

    [[nodiscard]] std::optional<DocumentIdentity> advanceEpoch(const Document& document);
    [[nodiscard]] std::optional<DocumentIdentity> markClosing(const Document& document);
    [[nodiscard]] std::optional<DocumentIdentity> closeDocument(const Document& document);

    [[nodiscard]] DocumentIdentityValidation validate(
        DocumentInstanceId instanceId,
        DocumentLifecycleEpoch lifecycleEpoch) const;

private:
    friend class Application;
    void discardUnpublishedDocument(const Document& document) noexcept;
#if defined(FREECAD_DOCUMENTFILEWRITER_TEST_API)
    friend class Internal::CollaborationRegistryTestAccess;
#endif

    struct PreparedDocumentClose
    {
        DocumentIdentity closingIdentity;
        DocumentLifecycleEpoch closedEpoch {0};
        bool tombstoneQueued {false};
    };

    struct DocumentCloseTarget
    {
        const Document* document;
        DocumentIdentity expectedIdentity;
    };

    using IdentityByDocument = std::unordered_map<const Document*, DocumentIdentity>;
    using IdentityByInstance = std::unordered_map<DocumentInstanceId, DocumentIdentity>;

    [[nodiscard]] static DocumentInstanceId allocateInstanceId();
    [[nodiscard]] static DocumentLifecycleEpoch allocateLifecycleEpoch();

    [[nodiscard]] DocumentLifecycleEpoch reserveLifecycleEpoch();
    [[nodiscard]] std::optional<DocumentIdentity> advanceEpoch(
        const Document& document,
        DocumentLifecycleEpoch reservedEpoch);
    // Callers must keep every target alive and exclude lifecycle changes until
    // completion. The registry mutex serializes identity validation and the
    // all-or-none publication of Closing within this call.
    [[nodiscard]] std::optional<std::vector<PreparedDocumentClose>>
    prepareDocumentCloses(std::span<const DocumentCloseTarget> targets);
    [[nodiscard]] std::optional<PreparedDocumentClose>
    prepareDocumentClose(const Document& document);
    [[nodiscard]] bool prepareDocumentClosesLocked(
        std::span<const DocumentCloseTarget> targets,
        std::span<PreparedDocumentClose> prepared,
        bool validateExpectedIdentity);
    [[nodiscard]] std::optional<DocumentIdentity> completePreparedDocumentClose(
        const Document& document,
        const PreparedDocumentClose& prepared);

    void updateIdentityLocked(const Document* document, const DocumentIdentity& identity);
    void retainTombstoneLocked(const DocumentIdentity& identity);
    void evictClosedTombstonesLocked();

    const std::size_t _tombstoneCapacity;
    mutable std::mutex _mutex;
    IdentityByDocument _byDocument;
    IdentityByInstance _byInstance;
    std::deque<DocumentInstanceId> _tombstoneOrder;

#if defined(FREECAD_DOCUMENTFILEWRITER_TEST_API)
    using TombstonePreparationTestHook = void (*)();
    inline static std::atomic<TombstonePreparationTestHook>
        _tombstonePreparationTestHook {nullptr};
#endif
};

}  // namespace App

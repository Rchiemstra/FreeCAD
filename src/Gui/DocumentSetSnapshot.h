// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include <App/Application.h>
#include <App/CollaborationRegistry.h>
#include <App/Document.h>

namespace Gui
{

/// Bind a close preflight to the complete live document set, across modal callbacks.
class DocumentSetSnapshot
{
public:
    DocumentSetSnapshot()
    {
        const auto& registry = App::GetApplication().collaborationRegistry();
        const auto documents = App::GetApplication().getDocuments();
        entries.reserve(documents.size());
        for (auto* document : documents) {
            const auto identity = registry.identity(*document);
            if (!identity || identity->state != App::DocumentLifecycleState::Live) {
                complete = false;
                continue;
            }
            auto changed = std::make_shared<std::atomic<bool>>(false);
            auto observed = std::make_shared<ObservedContent>();
            entries.push_back(
                {document,
                 identity->instanceId,
                 changed,
                 observed,
                 document->signalFileChangeStateChanged().connect([changed,
                                                                   observed](const App::Document& doc) {
                     std::lock_guard lock(observed->mutex);
                     // During our own legacy save, distinguish a failure-only
                     // notification from a persistent edit. Otherwise every
                     // state change conservatively invalidates authorization.
                     if (!observed->tokens || doc.getPersistentFileChangeTokens() != *observed->tokens
                         || doc.FileName.getStrValue() != observed->fileName) {
                         changed->store(true);
                     }
                 })}
            );
        }
    }

    bool matches() const
    {
        if (!complete) {
            return false;
        }
        const auto current = App::GetApplication().getDocuments();
        if (current.size() != entries.size()) {
            return false;
        }
        for (const auto& entry : entries) {
            // Never dereference a captured pointer before checking live membership.
            if (std::find(current.begin(), current.end(), entry.document) == current.end()) {
                return false;
            }
            const auto identity = App::GetApplication().collaborationRegistry().identity(
                *entry.document
            );
            // Save As may change the epoch; only replacement changes the instance.
            if (!identity || identity->instanceId != entry.instanceId
                || identity->state != App::DocumentLifecycleState::Live) {
                return false;
            }
        }
        return true;
    }

    void beginSynchronousSave(const App::Document* document)
    {
        for (const auto& entry : entries) {
            if (entry.document == document) {
                std::lock_guard lock(entry.observed->mutex);
                // Called only for a quiescent document without an execution lane.
                // Snapshot construction never reads a busy lane's model state.
                entry.observed->tokens = document->getPersistentFileChangeTokens();
                entry.observed->fileName = document->FileName.getStrValue();
                return;
            }
        }
    }

    void endSynchronousSave(const App::Document* document)
    {
        for (const auto& entry : entries) {
            if (entry.document == document) {
                std::lock_guard lock(entry.observed->mutex);
                entry.observed->tokens.reset();
                return;
            }
        }
    }

    /// Only our own successful, clean synchronous save can accept a new state.
    void acceptChanges(const App::Document* document)
    {
        for (const auto& entry : entries) {
            if (entry.document == document) {
                entry.changed->store(false);
                return;
            }
        }
    }

    bool hasUnapprovedChanges() const
    {
        return std::any_of(entries.begin(), entries.end(), [](const auto& entry) {
            return entry.changed->load();
        });
    }

private:
    struct ObservedContent
    {
        std::mutex mutex;
        std::optional<std::array<std::uint64_t, 6>> tokens;
        std::string fileName;
    };

    struct Entry
    {
        App::Document* document;
        App::DocumentInstanceId instanceId;
        // Signals may retain their callback, including while GUI hooks are absent.
        std::shared_ptr<std::atomic<bool>> changed;
        std::shared_ptr<ObservedContent> observed;
        fastsignals::scoped_connection connection;
    };

    std::vector<Entry> entries;
    bool complete {true};
};

}  // namespace Gui

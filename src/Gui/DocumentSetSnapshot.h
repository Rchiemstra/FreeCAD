// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once

#include <algorithm>
#include <memory>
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
            auto changed = std::make_shared<bool>(false);
            entries.push_back(
                {document,
                 identity->instanceId,
                 changed,
                 document->signalFileChangeStateChanged().connect([changed](const App::Document&) {
                     *changed = true;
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

    void acceptChanges(const App::Document* document)
    {
        for (const auto& entry : entries) {
            if (entry.document == document) {
                *entry.changed = false;
                return;
            }
        }
    }

    bool hasUnapprovedChanges() const
    {
        return std::any_of(entries.begin(), entries.end(), [](const auto& entry) {
            return *entry.changed;
        });
    }

private:
    struct Entry
    {
        App::Document* document;
        App::DocumentInstanceId instanceId;
        // Main-thread signals may retain their callback across a nested event loop.
        std::shared_ptr<bool> changed;
        fastsignals::scoped_connection connection;
    };

    std::vector<Entry> entries;
    bool complete {true};
};

}  // namespace Gui

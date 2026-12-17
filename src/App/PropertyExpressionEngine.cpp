// SPDX-License-Identifier: LGPL-2.1-or-later

/***************************************************************************
 *   Copyright (c) 2015 Eivind Kvedalen <eivind@kvedalen.name>             *
 *                                                                         *
 *   This file is part of the FreeCAD CAx development system.              *
 *                                                                         *
 *   This library is free software; you can redistribute it and/or         *
 *   modify it under the terms of the GNU Library General Public           *
 *   License as published by the Free Software Foundation; either          *
 *   version 2 of the License, or (at your option) any later version.      *
 *                                                                         *
 *   This library  is distributed in the hope that it will be useful,      *
 *   but WITHOUT ANY WARRANTY; without even the implied warranty of        *
 *   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the         *
 *   GNU Library General Public License for more details.                  *
 *                                                                         *
 *   You should have received a copy of the GNU Library General Public     *
 *   License along with this library; see the file COPYING.LIB. If not,    *
 *   write to the Free Software Foundation, Inc., 59 Temple Place,         *
 *   Suite 330, Boston, MA  02111-1307, USA                                *
 *                                                                         *
 ***************************************************************************/

#include <algorithm>
#include <mutex>
#include <typeinfo>
#include <boost/graph/topological_sort.hpp>
#include <boost/unordered/unordered_map.hpp>
#include <boost_graph_adjacency_list.hpp>

#include <App/Application.h>
#include <App/Document.h>
#include <App/DocumentCollaborationService.h>
#include <App/DocumentObject.h>
#include <App/DocumentObserver.h>
#include <App/DocumentWouldBlock.h>
#include <App/Transactions.h>
#include <Base/Reader.h>
#include <Base/Tools.h>
#include <Base/Writer.h>
#include <CXX/Objects.hxx>

#include "PropertyExpressionEngine.h"
#include "ExpressionVisitors.h"
#include "private/RecomputeBacklinkTarget.h"


FC_LOG_LEVEL_INIT("App", true);

using namespace App;
using namespace Base;
using namespace boost;
namespace sp = std::placeholders;

TYPESYSTEM_SOURCE_ABSTRACT(App::PropertyExpressionContainer, App::PropertyXLinkContainer)

namespace
{
template<typename T>
bool sameWeakOwner(const std::weak_ptr<T>& left, const std::weak_ptr<T>& right)
{
    return !left.owner_before(right) && !right.owner_before(left);
}

struct DynamicPropertyPath
{
    Internal::RecomputeObjectAttachment attachment;
    std::string name;

    static DynamicPropertyPath capture(const DocumentObject& owner, std::string name)
    {
        const auto attachment = Internal::recomputeObjectAttachment(&owner);
        if (!attachment) {
            throw Base::RuntimeError("Dynamic property owner is not attached to its document");
        }
        return {*attachment, std::move(name)};
    }

    // The caller supplies an admitted owner. The path alone cannot keep an
    // object alive or resolve to a replacement with the same name.
    ObjectIdentifier bind(const DocumentObject& owner) const
    {
        {
            std::lock_guard lock(Internal::recomputeBacklinkMutex());
            const auto target = Internal::lockRecomputeBindingLocked(attachment.target,
                                                                    attachment.incarnation);
            if (!target || target->object != &owner) {
                throw Base::RuntimeError("Dynamic property owner attachment changed");
            }
        }
        return ObjectIdentifier(&owner, name);
    }
};

const DocumentObject& dynamicPropertyOwner(const Property& property)
{
    const auto* owner = freecad_cast<const DocumentObject*>(property.getContainer());
    if (!owner) {
        throw Base::TypeError("Property must be owned by a document object.");
    }
    if (!property.hasName()) {
        throw Base::RuntimeError("Property must have a name.");
    }
    return *owner;
}

// This synchronizes registry metadata only. A snapshot does not lease an
// object: callers still need the existing owner/admission lifetime guarantees
// while inspecting a container or invoking a callback.
class ExpressionContainerRegistry
{
    using OwnerIndex = std::multimap<std::weak_ptr<Internal::RecomputeBacklinkTarget>,
                                     PropertyExpressionContainer*, std::owner_less<void>>;

public:
    enum class View { All, Runtime };
    using Token = std::shared_ptr<const char>;
    struct AttachedOwner
    {
        Internal::RecomputeObjectAttachment attachment;
        bool isEngine;
    };

    struct CopyOwner
    {
        std::weak_ptr<Internal::RecomputeBacklinkTarget> object;
        std::weak_ptr<Internal::CollaborationServiceLifetimeGate> documentGate;
        const Document* document;
    };

    struct Entry
    {
        PropertyExpressionContainer* container;
        Token identity;
        std::optional<AttachedOwner> attachedOwner;
        bool detachedTransactionSnapshot = false;
        std::optional<CopyOwner> copyOwner;
        std::weak_ptr<PropertyExpressionContainer> ownedSnapshot;
        Internal::ExpressionTransactionCopyFactory copyFactory = nullptr;
        std::weak_ptr<void> dynamicLifetime;
    };

    struct CopyFactoryRegistration
    {
        Internal::ExpressionTransactionCopyFactory factory;
        Token identity;
    };

    struct TransactionCopyOwner
    {
        std::optional<CopyOwner> owner;
        bool withdrawn = false;
    };

    struct RewriteTarget
    {
        std::shared_ptr<void> lifetime;
        PropertyExpressionContainer* container = nullptr;
    };

    void insert(PropertyExpressionContainer* container,
                const PropertyExpressionContainer* source = nullptr,
                Internal::ExpressionTransactionCopyFactory factory = nullptr)
    {
        std::lock_guard lock(mutex);
        Entry entry {container, std::make_shared<const char>(0), {}, false, {}, {}, factory, {}};
        if (const auto found = entries.find(source); found != entries.end()) {
            entry.copyOwner = originalCopyOwner(found->second);
        }
        // Prepare the index node before the container is published. Attachment
        // can then publish its owner without allocating after document insertion.
        auto ownerNode = owners.extract(owners.emplace(OwnerIndex::key_type {}, container));
        entries.emplace(container, Registration {std::move(entry), std::move(ownerNode)});
    }

    std::optional<CopyFactoryRegistration> copyFactory(const PropertyExpressionContainer* source)
    {
        std::lock_guard lock(mutex);
        const auto found = entries.find(source);
        if (found == entries.end() || !found->second.copyFactory) {
            return std::nullopt;
        }
        return CopyFactoryRegistration {found->second.copyFactory, found->second.identity};
    }

    void publishTransactionSnapshot(const PropertyExpressionContainer* source,
                                    const Token& identity,
                                    const std::shared_ptr<PropertyExpressionContainer>& copy)
    {
        std::lock_guard lock(mutex);
        const auto found = entries.find(source);
        if (found == entries.end() || found->second.identity != identity) {
            throw Base::RuntimeError("Cannot retain expression history after its source was withdrawn");
        }
        entries.emplace(copy.get(), Registration {
            Entry {copy.get(), std::make_shared<const char>(0), {}, true,
                   originalCopyOwner(found->second), copy, nullptr, {}}, {}});
    }

    void erase(PropertyExpressionContainer* container)
    {
        std::lock_guard lock(mutex);
        if (const auto found = entries.find(container); found != entries.end()) {
            static_cast<void>(extractOwner(found->second));
            entries.erase(found);
        }
    }

    void withdrawDocumentOwners(const Document& document)
    {
        std::lock_guard lock(mutex);
        std::erase_if(entries, [&](const auto& registration) {
            const auto& owner = registration.second.attachedOwner;
            if (!owner || owner->attachment.ownerDocument != &document) {
                return false;
            }
            static_cast<void>(extractOwner(registration.second));
            return true;
        });
    }

    void withdrawEmbeddedOwner(const std::shared_ptr<Internal::RecomputeBacklinkTarget>& owner)
    {
        std::lock_guard lock(mutex);
        const auto [first, last] = owners.equal_range(owner);
        for (auto it = first; it != last; ++it) {
            entries.erase(it->second);
        }
        owners.erase(first, last);
    }

    void publishOwner(PropertyExpressionContainer* container,
                      const AttachedOwner& owner)
    {
        std::lock_guard lock(mutex);
        if (const auto found = entries.find(container); found != entries.end()) {
            auto& entry = found->second;
            if (!entry.attachedOwner
                || !sameWeakOwner(entry.attachedOwner->attachment.target, owner.attachment.target)) {
                auto node = entry.attachedOwner ? extractOwner(entry) : std::move(entry.unlinkedOwner);
                if (!node) {
                    return;
                }
                node.key() = owner.attachment.target;
                owners.insert(std::move(node));
            }
            entry.attachedOwner = owner;
        }
    }

    void publishDynamicLifetime(PropertyExpressionContainer* container,
                                const std::shared_ptr<void>& lifetime)
    {
        std::lock_guard lock(mutex);
        if (const auto found = entries.find(container); found != entries.end()) {
            found->second.dynamicLifetime = lifetime;
        }
    }

    void markDetachedTransactionSnapshot(const PropertyExpressionContainer* source,
                                         const std::shared_ptr<PropertyExpressionContainer>& copy)
    {
        std::lock_guard lock(mutex);
        if (const auto found = entries.find(copy.get()); found != entries.end()) {
            found->second.detachedTransactionSnapshot = true;
            found->second.ownedSnapshot = copy;
            if (const auto original = entries.find(source); original != entries.end()) {
                found->second.copyOwner = originalCopyOwner(original->second);
            }
        }
    }

    TransactionCopyOwner transactionCopyOwner(
        const PropertyExpressionContainer* copy)
    {
        std::lock_guard lock(mutex);
        const auto found = entries.find(copy);
        if (found == entries.end()) {
            return {{}, true};
        }
        if (!found->second.detachedTransactionSnapshot || !found->second.copyOwner) {
            return {};
        }
        return {found->second.copyOwner};
    }

    // New registrations participate in the next traversal. Withdrawn entries
    // are checked against their original identity before each callback.
    std::vector<Entry> snapshot(View view = View::All)
    {
        std::lock_guard lock(mutex);
        std::vector<Entry> result;
        result.reserve(entries.size());
        for (const auto& [container, entry] : entries) {
            if (view == View::All || !entry.detachedTransactionSnapshot) {
                result.push_back(entry);
            }
        }
        return result;
    }

    bool contains(const Entry& entry, View view = View::All)
    {
        std::lock_guard lock(mutex);
        auto it = entries.find(entry.container);
        return it != entries.end() && it->second.identity == entry.identity
            && (view == View::All || !it->second.detachedTransactionSnapshot);
    }

    RewriteTarget readRewriteTarget(const Entry& entry)
    {
        std::lock_guard lock(mutex);
        const auto found = entries.find(entry.container);
        if (found == entries.end() || found->second.identity != entry.identity) {
            return {};
        }
        const auto& current = found->second;
        if (!current.detachedTransactionSnapshot) {
            if (!current.attachedOwner || !entry.attachedOwner) {
                return {};
            }
            const auto& expected = entry.attachedOwner->attachment;
            const auto& actual = current.attachedOwner->attachment;
            if (actual.ownerDocument != expected.ownerDocument
                || actual.incarnation != expected.incarnation
                || !sameWeakOwner(actual.target, expected.target)
                || !sameWeakOwner(actual.lifetimeGate, expected.lifetimeGate)) {
                return {};
            }
            auto lifetime = current.dynamicLifetime.lock();
            if (!lifetime && !sameWeakOwner(current.dynamicLifetime, std::weak_ptr<void>{})) {
                return {};
            }
            return {std::move(lifetime), current.container};
        }
        // A retired registration must not acquire a new shared read, even if
        // a previously admitted callback still keeps the copy alive.
        auto snapshot = current.ownedSnapshot.lock();
        auto* container = snapshot.get();
        return {std::move(snapshot), container};
    }

private:
    struct Registration: Entry
    {
        OwnerIndex::node_type unlinkedOwner;
    };

    OwnerIndex::node_type extractOwner(const Entry& entry)
    {
        if (entry.attachedOwner) {
            const auto [first, last] = owners.equal_range(entry.attachedOwner->attachment.target);
            for (auto it = first; it != last; ++it) {
                if (it->second == entry.container) {
                    return owners.extract(it);
                }
            }
        }
        return {};
    }

    static std::optional<CopyOwner> originalCopyOwner(const Entry& source)
    {
        if (source.attachedOwner) {
            const auto& attachment = source.attachedOwner->attachment;
            return CopyOwner {attachment.target, attachment.lifetimeGate, attachment.ownerDocument};
        }
        return source.copyOwner;
    }

    std::mutex mutex;
    std::map<const PropertyExpressionContainer*, Registration> entries;
    // Index published embedded owners so retirement can withdraw their
    // registrations without calling into the object or allocating memory.
    OwnerIndex owners;
};

ExpressionContainerRegistry& expressionContainers()
{
    // Containers can be destroyed during process teardown.
    static auto* registry = new ExpressionContainerRegistry;
    return *registry;
}
}  // namespace


namespace App::Internal
{
// Only published attached owners can use this admission. The registry token
// is metadata, not a lease; never hold its mutex while acquiring either lock.
struct AttachedExpressionRead
{
    std::unique_ptr<Document::XLinkObjectRead> read;
    std::unique_lock<std::recursive_mutex> lock;
    DocumentObject* owner = nullptr;
    ExpressionContainerRegistry::RewriteTarget target;
    static std::optional<AttachedExpressionRead> admit(
        const ExpressionContainerRegistry::Entry& entry);
};

std::optional<AttachedExpressionRead> AttachedExpressionRead::admit(
    const ExpressionContainerRegistry::Entry& entry)
{
    const auto& attachment = entry.attachedOwner->attachment;
    auto read = Document::readObjectAttachment(attachment);
    if (!read) {
        return std::nullopt;
    }
    auto* owner = read->object();
    std::unique_lock lock(owner->getDocument()->collaborationCommitMutex(), std::try_to_lock);
    if (!lock.owns_lock()) {
        throw Base::RuntimeError(
            "Cannot rebuild expression dependencies while a document is editing");
    }
    auto target = expressionContainers().readRewriteTarget(entry);
    if (!target.container) {
        return std::nullopt;
    }
    if (!target.lifetime && &owner->ExpressionEngine != target.container) {
        bool embedded = false;
        owner->visitEmbeddedProperties([&](Property* property) {
            embedded |= property == target.container;
        });
        if (!embedded) {
            return std::nullopt;
        }
    }
    return AttachedExpressionRead {std::move(read), std::move(lock), owner, std::move(target)};
}
}  // namespace App::Internal

// A registered transaction copy may follow the same object through reattachment.
static std::optional<Internal::RecomputeObjectAttachment> currentCopyAttachment(
    const ExpressionContainerRegistry::CopyOwner& owner,
    const std::shared_ptr<Internal::CollaborationServiceLifetimeGate>& gate)
{
    std::lock_guard lock(Internal::recomputeBacklinkMutex());
    const auto token = owner.object.lock();
    if (token && token->attached && token->ownerDocument == owner.document
        && token->lifetimeGate.lock() == gate) {
        return Internal::RecomputeObjectAttachment {token, gate, owner.document, token->attachmentId};
    }
    return std::nullopt;
}

template<typename Callback, typename ForeignDetachedCallback>
void PropertyExpressionContainer::visitExpressionContainers(const Callback& callback,
                                                            const ForeignDetachedCallback& foreignDetached)
{
    auto& registry = expressionContainers();
    for (const auto& entry : registry.snapshot()) {
        if (entry.attachedOwner) {
            if (const auto admitted = Internal::AttachedExpressionRead::admit(entry)) {
                callback(*admitted->target.container);
                continue;
            }
        }
        const auto historyOwner = entry.attachedOwner
            ? std::optional(ExpressionContainerRegistry::CopyOwner {
                entry.attachedOwner->attachment.target, entry.attachedOwner->attachment.lifetimeGate,
                entry.attachedOwner->attachment.ownerDocument})
            : entry.copyOwner;
        if (!historyOwner) {
            continue;
        }
        const auto token = historyOwner->object.lock();
        const auto gate = historyOwner->documentGate.lock();
        if (!token || !gate) {
            continue;
        }
        const auto rewrite = [&] {
            const auto target = registry.readRewriteTarget(entry);
            if (target.container) {
                callback(*target.container);
            }
        };
        if (entry.detachedTransactionSnapshot) {
            if (const auto attachment = currentCopyAttachment(*historyOwner, gate)) {
                if (const auto read = Document::readObjectAttachment(*attachment)) {
                    std::unique_lock lock(read->object()->getDocument()->collaborationCommitMutex(),
                                          std::try_to_lock);
                    if (!lock.owns_lock()) {
                        throw Base::RuntimeError("Cannot rewrite expression history while its document is editing");
                    }
                    rewrite();
                }
                continue;
            }
        }
        bool detached = false;
        {
            std::lock_guard lock(Internal::recomputeBacklinkMutex());
            detached = token->detachedHistoryDocument == historyOwner->document && !token->attached;
        }
        if (detached && !Internal::DetachedHistoryObjectRead::visit(
                token, gate, historyOwner->document, [&](const DocumentObject&) { rewrite(); })) {
            if (!registry.contains(entry)) {
                continue;
            }
            const auto queued = Internal::DetachedHistoryObjectRead::post(
                historyOwner->object, gate, historyOwner->document,
                [entry, foreignDetached](const DocumentObject& owner) {
                    const auto target = expressionContainers().readRewriteTarget(entry);
                    if (target.container) {
                        foreignDetached(*target.container, owner);
                    }
                }, Internal::DetachedHistoryObjectRead::Timing::BeforeReplay);
            if (!queued && registry.contains(entry)) {
                throw Base::RuntimeError("Cannot queue a retained expression rewrite while its document is editing");
            }
        }
    }
}

PropertyExpressionContainer::PropertyExpressionContainer()
    : PropertyExpressionContainer(RegistryPublication::Immediate)
{}

PropertyExpressionContainer::PropertyExpressionContainer(RegistryPublication publication)
{
    static const bool hooksRegistered = [] {
        // Roll back earlier connections if a later connection fails.
        fastsignals::scoped_connection relabel(GetApplication().signalRelabelDocument.connect(
            PropertyExpressionContainer::slotRelabelDocument));
        fastsignals::scoped_connection rename(GetApplication().signalRenameDynamicProperty.connect(
            PropertyExpressionContainer::slotRenameDynamicProperty));
        fastsignals::scoped_connection move(GetApplication().signalMoveDynamicProperty.connect(
            PropertyExpressionContainer::slotMoveDynamicProperty));
        const auto onUndo = [](const Document& source) {
            // Engines rebuild their property-specific and hidden edges below.
            // Other expression containers (notably Spreadsheet Cells) need
            // the same restoration, with their own runtime dependency hooks.
            const auto runtime = ExpressionContainerRegistry::View::Runtime;
            for (const auto& entry : expressionContainers().snapshot(runtime)) {
                if (!entry.attachedOwner || entry.attachedOwner->isEngine
                    || entry.attachedOwner->attachment.ownerDocument == &source) {
                    continue;
                }
                const auto admitted = Internal::AttachedExpressionRead::admit(entry);
                if (!admitted) {
                    continue;
                }
                auto* container = admitted->target.container;
                auto* owner = admitted->owner;
                const auto expressions = container->getExpressions();
                bool affected = false;
                for (const auto& binding : expressions) {
                    if (!binding.second) {
                        continue;
                    }
                    for (const auto& identifier : binding.second->getIdentifiers()) {
                        affected |= identifier.first.getDocument() == &source;
                    }
                }
                if (affected) {
                    std::map<DocumentObject*, bool> deps;
                    std::vector<std::string> labels;
                    for (const auto& binding : expressions) {
                        if (binding.second) {
                            binding.second->getDepObjects(deps, &labels);
                        }
                    }
                    container->registerLabelReferences(std::move(labels));
                    container->updateDeps(std::move(deps));
                    owner->clearOutListCache();
                    container->StatusBits.set(Property::Touched);
                }
            }
        };
        fastsignals::scoped_connection undo(GetApplication().signalUndoDocument.connect(onUndo));
        // Ordinary connections do not disconnect when their handles are destroyed.
        relabel.release();
        rename.release();
        move.release();
        undo.release();
        return true;
    }();
    (void)hooksRegistered;
    if (publication == RegistryPublication::Immediate) {
        publishExpressionContainer();
    }
}

void PropertyExpressionContainer::publishExpressionContainer(
    Internal::ExpressionTransactionCopyFactory factory)
{
    expressionContainers().insert(this, nullptr, factory);
}

void PropertyExpressionContainer::publishExpressionCopy(const PropertyExpressionContainer& source)
{
    expressionContainers().insert(this, &source);
}

bool PropertyExpressionContainer::visitTransactionCopyOwner(
    const std::function<void(const DocumentObject&)>& visitor) const
{
    const auto [originalOwner, withdrawn] = expressionContainers().transactionCopyOwner(this);
    if (withdrawn) {
        // A rewrite traversal may still own the snapshot after history retires it.
        // No subsequent replay can see this copy.
        return true;
    }
    if (!originalOwner) {
        return false;
    }
    const auto target = originalOwner->object.lock();
    const auto documentGate = originalOwner->documentGate.lock();
    if (!target || !documentGate) {
        return false;
    }
    std::optional<Internal::RecomputeObjectAttachment> attachment;
    {
        std::lock_guard lock(Internal::recomputeBacklinkMutex());
        // Undo can give this same object a new attachment in its original document.
        if (target->attached && target->ownerDocument == originalOwner->document
            && target->lifetimeGate.lock() == documentGate) {
            attachment.emplace(target, documentGate, originalOwner->document,
                               target->attachmentId);
        }
    }
    auto read = attachment ? Document::readObjectAttachment(*attachment) : nullptr;
    if (!read) {
        return Internal::DetachedHistoryObjectRead::visit(
            target, documentGate, originalOwner->document, visitor);
    }
    auto* owner = read->object();
    std::unique_lock lock(owner->getDocument()->collaborationCommitMutex(), std::try_to_lock);
    if (!lock.owns_lock()) {
        throw Base::RuntimeError("Cannot rewrite expression history while its document is editing");
    }
    visitor(*owner);
    return true;
}

void PropertyExpressionContainer::withdrawExpressionContainer()
{
    expressionContainers().erase(this);
}

void PropertyExpressionContainer::withdrawDocumentOwners(const Document& document)
{
    expressionContainers().withdrawDocumentOwners(document);
}

void PropertyExpressionContainer::withdrawEmbeddedOwner(
    const std::shared_ptr<Internal::RecomputeBacklinkTarget>& owner)
{
    expressionContainers().withdrawEmbeddedOwner(owner);
}

PropertyExpressionContainer::~PropertyExpressionContainer()
{
    // Transaction-owned snapshots are withdrawn before derived teardown;
    // other containers still require their owners to serialize destruction.
    unregisterLabelReferences();
    unregisterElementReference();
    expressionContainers().erase(this);
}

std::shared_ptr<Property> PropertyExpressionContainer::copyTransactionSnapshot(
    const Property& original)
{
    auto& registry = expressionContainers();
    const auto* source = dynamic_cast<const PropertyExpressionContainer*>(&original);
    const auto registration = source ? registry.copyFactory(source) : std::nullopt;
    auto* unpublished = registration ? registration->factory(*source) : nullptr;

    // Withdraw the copy before the most-derived destructor runs, even if a
    // rewrite traversal outlives the transaction's ownership.
    std::shared_ptr<Property> snapshot(unpublished ? unpublished : original.Copy(),
                                       [](Property* copy) {
                                           withdrawTransactionSnapshot(copy);
                                           delete copy;
                                       });
    snapshot->setStatusValue(original.getStatus());

    if (unpublished) {
        // The registry can discover the built-in clone only after shared ownership.
        registry.publishTransactionSnapshot(
            source, registration->identity,
            std::shared_ptr<PropertyExpressionContainer>(snapshot, unpublished));
    }
    else if (const auto copy = std::dynamic_pointer_cast<PropertyExpressionContainer>(snapshot);
             copy && !copy->getContainer()) {
        // Extension properties keep their virtual Copy path and publication semantics.
        registry.markDetachedTransactionSnapshot(source, copy);
    }
    return snapshot;
}

void PropertyExpressionContainer::withdrawTransactionSnapshot(Property* property)
{
    if (auto* container = dynamic_cast<PropertyExpressionContainer*>(property)) {
        expressionContainers().erase(container);
    }
}

void PropertyExpressionContainer::slotRelabelDocument(const App::Document& doc)
{
    // Track living PropertyExpressionContainers including those inside the
    // undo/redo stack,
    // because document relabel is not undoable/redoable.

    const auto oldLabel = doc.getOldLabel();
    const auto newLabel = doc.Label.getStrValue();
    if (oldLabel != newLabel) {
        auto* source = const_cast<Document*>(&doc);
        const auto sourceGate = propertyLinkLifetimeGate(source->collaborationService());
        const auto relabel = [oldLabel, newLabel, source, sourceGate](auto& container, const DocumentObject&) {
            if (container.relabelRetainedDocumentExpressions(oldLabel, newLabel)) {
                return;
            }
            const auto admitted = propertyLinkPinLifetimeGate(sourceGate.lock());
            if (!admitted) {
                return;
            }
            std::unique_lock lock(source->collaborationCommitMutex(), std::try_to_lock);
            if (!lock.owns_lock()) {
                throw DocumentWouldBlock("The relabeled expression document is editing");
            }
            if (source->getOldLabel() == oldLabel && source->Label.getStrValue() == newLabel) {
                container.onRelabeledDocument(*source);
            }
        };
        visitExpressionContainers([&](auto& container) { container.onRelabeledDocument(doc); }, relabel);
    }
}

bool PropertyExpressionContainer::relabelRetainedDocumentExpressions(const std::string&,
                                                                     const std::string&)
{
    return false;
}

void PropertyExpressionContainer::slotRenameDynamicProperty(const App::Property& prop, const char* oldName)
{
    // ObjectIdentifier paths are App::DocumentObject-scoped. GUI-owned
    // ViewProvider properties share the rename signal but cannot participate
    // in App expression paths.
    if (!dynamic_cast<const App::DocumentObject*>(prop.getContainer())) {
        return;
    }
    const auto& owner = dynamicPropertyOwner(prop);
    rewriteDynamicPropertyPaths(owner, oldName, owner, prop.getName());
}

void PropertyExpressionContainer::slotMoveDynamicProperty(const App::Property& prop,
                                                          const App::DocumentObject& targetObj)
{
    rewriteDynamicPropertyPaths(dynamicPropertyOwner(prop), prop.getName(), targetObj,
                                prop.getName(), MovePublication::active());
}

thread_local PropertyExpressionContainer::MovePublication*
    PropertyExpressionContainer::MovePublication::current = nullptr;

PropertyExpressionContainer::MovePublication::MovePublication()
    : previous(current)
    , state(std::make_shared<std::atomic<State>>(State::Pending))
{
    current = this;
}

PropertyExpressionContainer::MovePublication::~MovePublication()
{
    auto expected = State::Pending;
    state->compare_exchange_strong(expected, State::Failed);
    current = previous;
}

void PropertyExpressionContainer::MovePublication::complete() noexcept
{
    state->store(State::Completed, std::memory_order_release);
}

std::shared_ptr<const std::atomic<PropertyExpressionContainer::MovePublication::State>>
PropertyExpressionContainer::MovePublication::active()
{
    return current ? current->state : nullptr;
}

void PropertyExpressionContainer::rewriteDynamicPropertyPaths(
    const DocumentObject& source, const char* oldName, const DocumentObject& destination,
    const char* newName, std::shared_ptr<const std::atomic<MovePublication::State>> move)
{
    const auto from = DynamicPropertyPath::capture(source, oldName);
    auto to = &source == &destination ? from : DynamicPropertyPath::capture(destination, newName);
    to.name = newName;
    const std::map<ObjectIdentifier, ObjectIdentifier> paths {
        {from.bind(source), to.bind(destination)}};

    visitExpressionContainers([&](auto& container) { container.renameObjectIdentifiers(paths); },
        [from, to, move](auto& container, const DocumentObject& owner) {
            if (move) {
                const auto state = move->load(std::memory_order_acquire);
                if (state == MovePublication::State::Failed) {
                    return;
                }
                if (state == MovePublication::State::Pending) {
                    throw DocumentWouldBlock("The source dynamic property move is still open");
                }
            }
            ObjectIdentifier::ReadScope scope(owner);
            const auto oldOwner = Document::readObjectAttachment(from.attachment);
            const auto newOwner = Document::readObjectAttachment(to.attachment);
            if (!oldOwner || !newOwner || !scope.admit(*oldOwner->object())
                || !scope.admit(*newOwner->object())) {
                throw Base::RuntimeError("Dynamic property owner attachment changed");
            }
            container.rewriteRetainedObjectIdentifiers({
                {from.bind(*oldOwner->object()), to.bind(*newOwner->object())}}, owner);
        });
}

std::map<ObjectIdentifier, ObjectIdentifier>
PropertyExpressionContainer::renamedPropertyIdentifiers(const Property& property, const char* oldName)
{
    const auto& owner = dynamicPropertyOwner(property);
    auto from = DynamicPropertyPath::capture(owner, oldName);
    auto to = from;
    to.name = property.getName();
    return {{from.bind(owner), to.bind(owner)}};
}

std::map<ObjectIdentifier, ObjectIdentifier> PropertyExpressionContainer::movedPropertyIdentifiers(
    const Property& property, const DocumentObject& destination)
{
    const auto& source = dynamicPropertyOwner(property);
    const auto from = DynamicPropertyPath::capture(source, property.getName());
    const auto to = DynamicPropertyPath::capture(destination, from.name);
    return {{from.bind(source), to.bind(destination)}};
}

///////////////////////////////////////////////////////////////////////////////////////

/* The cycle_detector struct is used by the boost graph routines to detect
 * cycles in the graph. */
struct cycle_detector: public boost::dfs_visitor<>
{
    cycle_detector(bool& has_cycle, int& src)
        : _has_cycle(has_cycle)
        , _src(src)
    {}

    template<class Edge, class Graph>
    void back_edge(Edge e, Graph& g)
    {
        _has_cycle = true;
        _src = source(e, g);
    }

protected:
    bool& _has_cycle;
    int& _src;
};

using DiGraph = boost::adjacency_list<boost::listS, boost::vecS, boost::directedS>;
struct PropertyExpressionEngine::Private
{
    // For some reason, MSVC has trouble with vector of scoped_connection if
    // defined in header, hence the private structure here.
    std::vector<fastsignals::scoped_connection> conns;
    std::unordered_map<std::string, std::vector<ObjectIdentifier>> propMap;
    struct ExternalSource
    {
        // Relabeling rewrites expressions in place without rebuilding dependencies.
        // Weak ownership identifies surviving bindings without retaining removed
        // expressions or mistaking newly allocated expressions for old ones.
        std::set<std::weak_ptr<Expression>, std::owner_less<std::weak_ptr<Expression>>> bindings;
        std::string filePath;
        std::string objectName;
        LinkScope scope = LinkScope::Global;
    };
    std::map<std::string, ExternalSource> externalSources;

    static void copyExternalSources(const PropertyExpressionEngine& from,
                                    PropertyExpressionEngine& to)
    {
        if (!from.pimpl || from.pimpl->externalSources.empty()) {
            return;
        }
        if (!to.pimpl) {
            to.pimpl = std::make_unique<Private>();
        }
        for (const auto& [key, source] : from.pimpl->externalSources) {
            ExternalSource copy;
            copy.filePath = source.filePath;
            copy.objectName = source.objectName;
            copy.scope = source.scope;
            // Capture current file identity, including a Save As since the last
            // dependency rebuild. History owns no live PropertyXLink callbacks.
            const auto link = from._XLinks.find(key);
            if (link != from._XLinks.end()) {
                copy.filePath = link->second->getDocumentPath();
                copy.objectName = link->second->getObjectName();
                copy.scope = link->second->getScope();
            }
            for (const auto& [path, info] : from.expressions) {
                if (info.expression && source.bindings.contains(info.expression)) {
                    const auto target = to.expressions.find(path);
                    if (target != to.expressions.end() && target->second.expression) {
                        copy.bindings.insert(target->second.expression);
                    }
                }
            }
            if (!copy.bindings.empty()) {
                to.pimpl->externalSources.emplace(key, std::move(copy));
            }
        }
    }

    static bool shouldEvaluateOnRestore(const Property* prop,
                                        const std::shared_ptr<Expression>& expression)
    {
        if (!prop) {
            return false;
        }
        if (prop->testStatus(App::Property::Transient)
            || (prop->getType() & App::Prop_Transient)
            || prop->testStatus(App::Property::EvalOnRestore)) {
            return true;
        }

        // Restored dependent documents can contain a cached expression result
        // while their source document was saved with a newer value.  Such an
        // expression must be evaluated during restore so Document::afterRestore
        // touches the owner and the normal recompute reaches derived geometry.
        auto* target = freecad_cast<DocumentObject*>(prop->getContainer());
        if (!target || !target->getDocument() || !expression) {
            return false;
        }
        for (const auto& dependency : expression->getDeps()) {
            auto* source = dependency.first;
            if (source && source->getDocument() != target->getDocument()) {
                return true;
            }
        }
        return false;
    }

    /**
     * @brief Build a graph of all expressions in \a exprs.
     * @param exprs Expressions to use in graph
     * @param revNodes Map from int[nodeid] to ObjectIndentifer.
     * @param g Graph to update. May contain additional nodes than in revNodes, because of outside
     * dependencies.
     */
    static void buildGraph(const ExpressionMap& exprs,
                    boost::unordered_map<int, App::ObjectIdentifier>& revNodes,
                    DiGraph& g,
                    ExecuteOption option = ExecuteAll)
    {
        boost::unordered_map<ObjectIdentifier, int> nodes;
        std::vector<Edge> edges;

        // Build data structure for graph
        for (const auto& expr : exprs) {
            if (option != ExecuteAll) {
                auto prop = expr.first.getProperty();
                if (!prop) {
                    throw Base::RuntimeError("Path does not resolve to a property.");
                }
                bool is_output =
                    prop->testStatus(App::Property::Output) || (prop->getType() & App::Prop_Output);
                if ((is_output && option == ExecuteNonOutput)
                    || (!is_output && option == ExecuteOutput)) {
                    continue;
                }
                if (option == ExecuteOnRestore
                    && !shouldEvaluateOnRestore(prop, expr.second.expression)) {
                    continue;
                }
            }
            buildGraphStructures(expr.first, expr.second.expression, nodes, revNodes, edges);
        }

        // Create graph.
        g.clear();
        for (std::size_t i = 0; i < nodes.size(); ++i) {
            add_vertex(g);
        }

        // Add edges to graph
        for (const auto& edge : edges) {
            add_edge(edge.first, edge.second, g);
        }

        // Check for cycles
        bool has_cycle = false;
        int src = -1;
        cycle_detector vis(has_cycle, src);
        depth_first_search(g, visitor(vis));

        if (has_cycle) {
            std::string s = revNodes[src].toString() + " reference creates a cyclic dependency.";

            throw Base::RuntimeError(s.c_str());
        }
    }

    static void buildGraphStructures(
    const ObjectIdentifier& path,
    const std::shared_ptr<Expression> expression,
    boost::unordered_map<ObjectIdentifier, int>& nodes,
    boost::unordered_map<int, ObjectIdentifier>& revNodes,
    std::vector<Edge>& edges)
    {
        /* Insert target property into nodes structure */
        if (nodes.find(path) == nodes.end()) {
            int s = nodes.size();

            revNodes[s] = path;
            nodes[path] = s;
        }
        else {
            revNodes[nodes[path]] = path;
        }

        /* Insert dependencies into nodes structure */
        ExpressionDeps deps;
        if (expression) {
            deps = expression->getDeps();
        }

        for (auto& dep : deps) {
            for (auto& info : dep.second) {
                if (info.first.empty()) {
                    continue;
                }
                for (auto& oid : info.second) {
                    ObjectIdentifier cPath(oid.canonicalPath());
                    if (nodes.find(cPath) == nodes.end()) {
                        int s = nodes.size();
                        nodes[cPath] = s;
                    }
                    edges.emplace_back(nodes[path], nodes[cPath]);
                }
            }
        }
    }
};

///////////////////////////////////////////////////////////////////////////////////////

TYPESYSTEM_SOURCE(App::PropertyExpressionEngine, App::PropertyExpressionContainer)


void PropertyExpressionContainer::publishAttachedOwner(
    const Internal::RecomputeObjectAttachment& owner)
{
    expressionContainers().publishOwner(
        this, {owner, dynamic_cast<PropertyExpressionEngine*>(this) != nullptr});
}

PropertyExpressionContainer::DynamicLifetime::~DynamicLifetime()
{
    Property::destroy(cleanerProperty);
    delete clearedProperty;
}

void PropertyExpressionContainer::publishDynamicLifetime(
    const std::shared_ptr<DynamicLifetime>& lifetime)
{
    expressionContainers().publishDynamicLifetime(this, lifetime);
    if (const auto* owner = dynamic_cast<const DocumentObject*>(getContainer())) {
        if (const auto attachment = Internal::recomputeObjectAttachment(owner)) {
            publishAttachedOwner(*attachment);
        }
    }
}

PropertyExpressionEngine::PropertyExpressionEngine()
    : PropertyExpressionEngine(RegistryPublication::Deferred)
{
    publishExpressionContainer([](const PropertyExpressionContainer& source)
                                  -> PropertyExpressionContainer* {
        if (typeid(source) != typeid(PropertyExpressionEngine)) {
            return nullptr;
        }
        return static_cast<const PropertyExpressionEngine&>(source).copyUnpublished().release();
    });
}

PropertyExpressionEngine::PropertyExpressionEngine(RegistryPublication publication)
    : PropertyExpressionContainer(publication)
    , validator(0)
{
    static const auto undoConnection = GetApplication().signalUndoDocument.connect(
        [](const Document& source) {
            // Source deletion retains foreign expression text, but retires its
            // runtime graph. Undo reattaches the source before this signal. The
            // replay admission keeps these owners pinned and locked; rebuild
            // only runtime state, without foreign property mutation callbacks.
            const auto runtime = ExpressionContainerRegistry::View::Runtime;
            for (const auto& entry : expressionContainers().snapshot(runtime)) {
                if (!entry.attachedOwner || !entry.attachedOwner->isEngine
                    || entry.attachedOwner->attachment.ownerDocument == &source) {
                    continue;
                }
                const auto admitted = Internal::AttachedExpressionRead::admit(entry);
                if (!admitted) {
                    continue;
                }
                auto* owner = admitted->owner;
                auto* engine = static_cast<PropertyExpressionEngine*>(admitted->target.container);
                bool affected = false;
                for (const auto& binding : engine->expressions) {
                    if (!binding.second.expression) {
                        continue;
                    }
                    for (const auto& identifier : binding.second.expression->getIdentifiers()) {
                        if (identifier.first.getDocument() == &source) {
                            affected = true;
                        }
                    }
                }
                if (affected) {
                    engine->rebuildDependencies();
                    owner->clearOutListCache();
                    engine->StatusBits.set(Property::Touched);
                }
            }
        });
}

PropertyExpressionEngine::~PropertyExpressionEngine()
{
    // Withdraw before this implementation starts dismantling its state.
    withdrawExpressionContainer();
    // Unregister before the derived expressions container is destroyed.
    unregisterLabelReferences();
    unregisterElementReference();
}

// fixme Should probably return something else than 0.
unsigned int PropertyExpressionEngine::getMemSize() const
{
    return 0;
}

std::unique_ptr<PropertyExpressionEngine> PropertyExpressionEngine::createUnpublishedCopy()
{
    return std::unique_ptr<PropertyExpressionEngine>(
        new PropertyExpressionEngine(RegistryPublication::Deferred));
}

std::unique_ptr<PropertyExpressionEngine> PropertyExpressionEngine::copyUnpublished() const
{
    auto engine = createUnpublishedCopy();

    for (const auto& it : expressions) {
        ExpressionInfo info;
        if (it.second.expression) {
            info.expression = std::shared_ptr<Expression>(it.second.expression->copy());
        }
        engine->expressions[it.first] = info;
    }

    engine->validator = validator;
    Private::copyExternalSources(*this, *engine);
    return engine;
}

Property* PropertyExpressionEngine::Copy() const
{
    auto engine = copyUnpublished();
    engine->publishExpressionContainer();
    return engine.release();
}

void PropertyExpressionEngine::hasSetValue()
{
    auto* owner = freecad_cast<App::DocumentObject*>(getContainer());
    if (!owner || !owner->isAttachedToDocument() || owner->isRestoring()
        || testFlag(LinkDetached)) {
        PropertyExpressionContainer::hasSetValue();
        return;
    }

    unregisterElementReference();
    UpdateElementReferenceExpressionVisitor<PropertyExpressionEngine> v(*this);
    for (auto& e : expressions) {
        auto expr = e.second.expression;
        if (expr) {
            if (!restoring) {
                expr->visit(v);
            }
        }
    }
    rebuildDependencies();

    PropertyExpressionContainer::hasSetValue();
}

void PropertyExpressionEngine::rebuildDependencies()
{
    std::map<App::DocumentObject*, bool> deps;
    std::map<std::pair<std::string, App::DocumentObject*>, bool> propDeps;
    std::vector<std::string> labels;
    std::map<std::string, Private::ExternalSource> externalSources;
    const auto* owner = freecad_cast<DocumentObject*>(getContainer());
    for (auto& e : expressions) {
        auto expr = e.second.expression;
        if (expr) {
            std::map<App::DocumentObject*, bool> expressionDeps;
            expr->getDepObjects(expressionDeps, &labels, &propDeps);
            for (const auto& [source, hidden] : expressionDeps) {
                const auto [it, inserted] = deps.emplace(source, hidden);
                if (!hidden || inserted) {
                    it->second = hidden;
                }
                if (owner && source && source->getDocument() != owner->getDocument()) {
                    externalSources[source->getFullName()].bindings.insert(expr);
                }
            }
            if (pimpl) {
                for (const auto& [source, info] : pimpl->externalSources) {
                    const auto link = _XLinks.find(source);
                    if (info.bindings.contains(expr) && link != _XLinks.end()
                        && !link->second->getValue()) {
                        externalSources[source].bindings.insert(expr);
                    }
                }
            }
        }
    }
    registerLabelReferences(std::move(labels));

    // A closed source has no live dependency objects. Retained bindings still
    // need their detached file links so reopening can reattach and rebuild the
    // graph. Drop links whose last binding was removed, as before.
    decltype(_XLinks) retainedLinks;
    for (auto it = _XLinks.begin(); it != _XLinks.end();) {
        if (!it->second->getValue() && externalSources.contains(it->first)) {
            retainedLinks.insert(_XLinks.extract(it++));
        }
        else {
            ++it;
        }
    }
    try {
        updateDeps(std::move(deps), &propDeps);
    }
    catch (...) {
        _XLinks.merge(retainedLinks);
        throw;
    }
    _XLinks.merge(retainedLinks);
    for (auto& [key, source] : externalSources) {
        const auto link = _XLinks.find(key);
        if (link != _XLinks.end()) {
            source.filePath = link->second->getDocumentPath();
            source.objectName = link->second->getObjectName();
            source.scope = link->second->getScope();
        }
    }
    if (!externalSources.empty() && !pimpl) {
        pimpl = std::make_unique<Private>();
    }
    if (pimpl) {
        pimpl->externalSources = std::move(externalSources);
    }

    if (pimpl) {
        pimpl->conns.clear();
        pimpl->propMap.clear();
    }
    // check if there is any hidden references
    bool hasHidden = false;
    for (auto& v : _Deps) {
        if (v.second) {
            hasHidden = true;
            break;
        }
    }
    if (hasHidden) {
        if (!pimpl) {
            pimpl = std::make_unique<Private>();
        }
        for (auto& e : expressions) {
            auto expr = e.second.expression;
            if (!expr) {
                continue;
            }
            for (auto& dep : expr->getIdentifiers()) {
                if (!dep.second) {
                    continue;
                }
                const ObjectIdentifier& var = dep.first;
                for (auto& vdep : var.getDep(true)) {
                    auto obj = vdep.first;
                    auto objName = obj->getFullName() + ".";
                    for (auto& propName : vdep.second) {
                        std::string key = objName + propName;
                        auto& propDeps = pimpl->propMap[key];
                        if (propDeps.empty()) {
                            // NOLINTBEGIN
                            if (!propName.empty()) {
                                pimpl->conns.emplace_back(obj->signalChanged.connect(
                                    std::bind(&PropertyExpressionEngine::slotChangedProperty,
                                              this,
                                              sp::_1,
                                              sp::_2)));
                            }
                            else {
                                pimpl->conns.emplace_back(obj->signalChanged.connect(
                                    std::bind(&PropertyExpressionEngine::slotChangedObject,
                                              this,
                                              sp::_1,
                                              sp::_2)));
                            }
                            // NOLINTEND
                        }
                        propDeps.push_back(e.first);
                    }
                }
            }
        }
    }
}

void PropertyExpressionEngine::updateHiddenReference(const std::string& key)
{
    if (!pimpl) {
        return;
    }
    auto it = pimpl->propMap.find(key);
    if (it == pimpl->propMap.end()) {
        return;
    }
    for (auto& var : it->second) {
        auto it = expressions.find(var);
        if (it == expressions.end() || it->second.busy) {
            continue;
        }
        Property* myProp = var.getProperty();
        if (!myProp) {
            continue;
        }
        Base::StateLocker guard(it->second.busy);
        App::any value;
        try {
            value = it->second.expression->getValueAsAny();
            if (!isAnyEqual(value, myProp->getPathValue(var))) {
                myProp->setPathValue(var, value);
            }
        }
        catch (Base::Exception& e) {
            e.reportException();
            FC_ERR("Failed to evaluate property binding " << myProp->getFullName()
                                                          << " on change of " << key);
        }
        catch (std::bad_cast&) {
            FC_ERR("Invalid type '" << value.type().name() << "' in property binding "
                                    << myProp->getFullName() << " on change of " << key);
        }
        catch (std::exception& e) {
            FC_ERR(e.what());
            FC_ERR("Failed to evaluate property binding " << myProp->getFullName()
                                                          << " on change of " << key);
        }
    }
}

void PropertyExpressionEngine::slotChangedObject(const App::DocumentObject& obj,
                                                 const App::Property&)
{
    updateHiddenReference(obj.getFullName());
}

void PropertyExpressionEngine::slotChangedProperty(const App::DocumentObject&,
                                                   const App::Property& prop)
{
    updateHiddenReference(prop.getFullName());
}

void PropertyExpressionEngine::Paste(const Property& from)
{
    const PropertyExpressionEngine& fromee = dynamic_cast<const PropertyExpressionEngine&>(from);

    AtomicPropertyChange signaller(*this);

    expressions.clear();
    for (auto& e : fromee.expressions) {
        ExpressionInfo info;
        if (e.second.expression) {
            info.expression = std::shared_ptr<Expression>(e.second.expression->copy());
        }
        expressions[e.first] = info;
        expressionChanged(e.first);
    }
    validator = fromee.validator;
    if (pimpl) {
        pimpl->externalSources.clear();
    }
    Private::copyExternalSources(fromee, *this);
    if (pimpl) {
        // Recreate detached links before hasSetValue rebuilds dependencies.
        // Their normal restore callback will rebuild the graph on source reopen.
        for (const auto& [key, source] : pimpl->externalSources) {
            if (!_XLinks.contains(key) && !source.filePath.empty() && !source.objectName.empty()) {
                std::unique_ptr<PropertyXLink> link(createXLink());
                link->setScope(source.scope);
                link->setValue(std::string(source.filePath), std::string(source.objectName), {});
                _XLinks.emplace(key, std::move(link));
            }
        }
    }
    signaller.tryInvoke();
}

void PropertyExpressionEngine::Save(Base::Writer& writer) const
{
    writer.Stream() << writer.ind() << "<ExpressionEngine count=\"" << expressions.size();
    if (PropertyExpressionContainer::_XLinks.empty()) {
        writer.Stream() << "\">" << std::endl;
        writer.incInd();
    }
    else {
        writer.Stream() << R"(" xlink="1">)" << std::endl;
        writer.incInd();
        PropertyExpressionContainer::Save(writer);
    }
    for (const auto& it : expressions) {
        std::string expression, comment;
        if (it.second.expression) {
            expression = it.second.expression->toString(true);
            comment = it.second.expression->comment;
        }

        writer.Stream() << writer.ind() << "<Expression path=\""
                        << Property::encodeAttribute(it.first.toString()) << "\" expression=\""
                        << Property::encodeAttribute(expression) << "\"";
        if (!comment.empty()) {
            writer.Stream() << " comment=\"" << Property::encodeAttribute(comment) << "\"";
        }
        writer.Stream() << "/>" << std::endl;
    }
    writer.decInd();
    writer.Stream() << writer.ind() << "</ExpressionEngine>" << std::endl;
}

void PropertyExpressionEngine::Restore(Base::XMLReader& reader)
{
    reader.readElement("ExpressionEngine");
    int count = reader.getAttribute<double>("count");

    if (reader.hasAttribute("xlink") && reader.getAttribute<bool>("xlink")) {
        PropertyExpressionContainer::Restore(reader);
    }

    restoredExpressions = std::make_unique<std::vector<RestoredExpression>>();
    restoredExpressions->reserve(count);
    for (int i = 0; i < count; ++i) {

        reader.readElement("Expression");
        restoredExpressions->emplace_back();
        auto& info = restoredExpressions->back();
        info.path = reader.getAttribute<const char*>("path");
        info.expr = reader.getAttribute<const char*>("expression");
        if (reader.hasAttribute("comment")) {
            info.comment = reader.getAttribute<const char*>("comment");
        }
    }

    reader.readEndElement("ExpressionEngine");
}

ObjectIdentifier PropertyExpressionEngine::canonicalPath(const ObjectIdentifier& oid) const
{
    DocumentObject* docObj = freecad_cast<DocumentObject*>(getContainer());

    // Am I owned by a DocumentObject?
    if (!docObj) {
        throw Base::RuntimeError("PropertyExpressionEngine must be owned by a DocumentObject.");
    }

    int ptype;
    Property* prop = oid.getProperty(&ptype);

    // oid pointing to a property...?
    if (!prop) {
        throw Base::RuntimeError(oid.resolveErrorString().c_str());
    }

    if (ptype || prop->getContainer() != getContainer()) {
        return oid;
    }

    // In case someone calls this with p pointing to a PropertyExpressionEngine for some reason
    if (prop->isDerivedFrom(PropertyExpressionEngine::classTypeId)) {
        return oid;
    }

    // Dispatch call to actual canonicalPath implementation
    return oid.canonicalPath();
}

size_t PropertyExpressionEngine::numExpressions() const
{
    return expressions.size();
}

void PropertyExpressionEngine::afterRestore()
{
    DocumentObject* docObj = freecad_cast<DocumentObject*>(getContainer());
    if (restoredExpressions && docObj) {
        Base::FlagToggler<bool> flag(restoring);
        AtomicPropertyChange signaller(*this);

        PropertyExpressionContainer::afterRestore();
        ObjectIdentifier::DocumentMapper mapper(this->_DocMap);

        for (auto& info : *restoredExpressions) {
            tryRestoreExpression(docObj, info);
        }
        signaller.tryInvoke();
    }
    restoredExpressions.reset();
}

void PropertyExpressionEngine::tryRestoreExpression(DocumentObject* docObj,
                                                    const RestoredExpression& info)
{
    try {
        ObjectIdentifier path = ObjectIdentifier::parse(docObj, info.path);
        if (!info.expr.empty()) {
            std::shared_ptr<Expression> expression(
                Expression::parse(docObj, info.expr));
            if (expression) {
                expression->comment = info.comment;
            }
            setValue(path, expression);
        }
    }
    catch (const Base::Exception& e) {
        FC_ERR("Failed to restore " << docObj->getFullName()
                                    << '.'
                                    << getName()
                                    << ": "
                                    << e.what());
    }
}

void PropertyExpressionEngine::onContainerRestored()
{
    Base::FlagToggler<bool> flag(restoring);
    unregisterElementReference();
    UpdateElementReferenceExpressionVisitor<PropertyExpressionEngine> v(*this);
    for (auto& e : expressions) {
        auto expr = e.second.expression;
        if (expr) {
            expr->visit(v);
        }
    }
    rebuildDependencies();
}

const boost::any PropertyExpressionEngine::getPathValue(const App::ObjectIdentifier& path) const
{
    // Get a canonical path
    ObjectIdentifier usePath(canonicalPath(path));

    auto i = expressions.find(usePath);
    if (i != expressions.end()) {
        return i->second;
    }

    return boost::any();
}

void PropertyExpressionEngine::setValue(const ObjectIdentifier& path,
                                        std::shared_ptr<Expression> expr)
{
    ObjectIdentifier usePath(canonicalPath(path));
    const Property* prop = usePath.getProperty();

    // Try to access value; it should trigger an exception if it is not supported, or if the path is
    // invalid
    prop->getPathValue(usePath);

    // Check if the current expression equals the new one and do nothing if so to reduce unneeded
    // computations
    auto it = expressions.find(usePath);
    if (it != expressions.end()
        && (expr == it->second.expression
            || (expr && it->second.expression && expr->isSame(*it->second.expression)))) {
        return;
    }

    if (expr) {
        std::string error = validateExpression(usePath, expr);
        if (!error.empty()) {
            throw Base::RuntimeError(error.c_str());
        }
        AtomicPropertyChange signaller(*this);
        expressions[usePath] = ExpressionInfo(expr);
        expressionChanged(usePath);
        signaller.tryInvoke();
    }
    else if (it != expressions.end()) {
        AtomicPropertyChange signaller(*this);
        expressions.erase(it);
        expressionChanged(usePath);
        signaller.tryInvoke();
    }
}

std::vector<App::ObjectIdentifier>
PropertyExpressionEngine::computeEvaluationOrder(ExecuteOption option)
{
    std::vector<App::ObjectIdentifier> evaluationOrder;
    boost::unordered_map<int, ObjectIdentifier> revNodes;
    DiGraph g;

    Private::buildGraph(expressions, revNodes, g, option);

    /* Compute evaluation order for expressions */
    std::vector<int> c;
    topological_sort(g, std::back_inserter(c));

    for (int i : c) {
        // we return the evaluation order for our properties, not the dependencies
        // the topo sort will contain node ids for both our props and their deps
        if (revNodes.find(i) != revNodes.end()) {
            evaluationOrder.push_back(revNodes[i]);
        }
    }

    return evaluationOrder;
}

DocumentObjectExecReturn* App::PropertyExpressionEngine::execute(ExecuteOption option,
                                                                 bool* touched)
{
    DocumentObject* docObj = freecad_cast<DocumentObject*>(getContainer());

    if (!docObj) {
        throw Base::RuntimeError("PropertyExpressionEngine must be owned by a DocumentObject.");
    }

    if (running) {
        return DocumentObject::StdReturn;
    }

    if (option == ExecuteOnRestore) {
        bool found = false;
        for (auto& e : expressions) {
            auto prop = e.first.getProperty();
            if (!prop) {
                continue;
            }
            if (Private::shouldEvaluateOnRestore(prop, e.second.expression)) {
                found = true;
                break;
            }
        }
        if (!found) {
            return DocumentObject::StdReturn;
        }
    }

    /* Resetter class, to ensure that the "running" variable gets set to false, even if
     * an exception is thrown.
     */

    class resetter
    {
    public:
        explicit resetter(bool& b)
            : _b(b)
        {
            _b = true;
        }
        ~resetter()
        {
            _b = false;
        }

    private:
        bool& _b;
    };

    resetter r(running);

    // Compute evaluation order
    std::vector<App::ObjectIdentifier> evaluationOrder = computeEvaluationOrder(option);
    std::vector<ObjectIdentifier>::const_iterator it = evaluationOrder.begin();

#ifdef FC_PROPERTYEXPRESSIONENGINE_LOG
    std::clog << "Computing expressions for " << getName() << std::endl;
#endif

    /* Evaluate the expressions, and update properties */
    for (; it != evaluationOrder.end(); ++it) {

        // Get property to update
        Property* prop = it->getProperty();

        if (!prop) {
            throw Base::RuntimeError("Path does not resolve to a property.");
        }

        DocumentObject* parent = freecad_cast<DocumentObject*>(prop->getContainer());

        /* Make sure property belongs to the same container as this PropertyExpressionEngine */
        if (parent != docObj) {
            throw Base::RuntimeError("Invalid property owner.");
        }

        /* Set value of property */
        App::any value;
        try {
            // Evaluate expression
            std::shared_ptr<App::Expression> expression = expressions[*it].expression;
            if (expression) {
                value = expression->getValueAsAny();

                // Enable value comparison for all expression bindings to reduce
                // unnecessary touch and recompute.
                //
                // This optimization is necessary for some hidden reference to
                // work because it introduce dependency loop. The repeativtive
                // recompute can be stopped if the expression evaluates the same
                // value.
                //
                // In the future, we can generalize the optimization to all
                // property modification, i.e. do not touch unless value change
                //
                // if (option == ExecuteOnRestore && prop->testStatus(Property::EvalOnRestore))
                {
                    if (isAnyEqual(value, prop->getPathValue(*it))) {
                        continue;
                    }
                    if (touched) {
                        *touched = true;
                    }
                }
                prop->setPathValue(*it, value);
            }
        }
        catch (Base::Exception& e) {
            std::ostringstream ss;
            ss << e.what() << std::endl << "in property binding '" << prop->getFullName() << "'";
            e.setMessage(ss.str());
            throw;
        }
        catch (std::bad_cast&) {
            std::ostringstream ss;
            ss << "Invalid type '" << value.type().name() << "'";
            ss << "\nin property binding '" << prop->getFullName() << "'";
            throw Base::TypeError(ss.str().c_str());
        }
        catch (std::exception& e) {
            std::ostringstream ss;
            ss << e.what() << "\nin property binding '" << prop->getFullName() << "'";
            throw Base::RuntimeError(ss.str().c_str());
        }
    }
    return DocumentObject::StdReturn;
}

void PropertyExpressionEngine::getPathsToDocumentObject(
    DocumentObject* obj,
    std::vector<App::ObjectIdentifier>& paths) const
{
    DocumentObject* owner = freecad_cast<DocumentObject*>(getContainer());

    if (!owner || owner == obj) {
        return;
    }

    for (auto& v : expressions) {
        if (!v.second.expression) {
            continue;
        }
        const auto& deps = v.second.expression->getDeps();
        auto it = deps.find(obj);
        if (it == deps.end()) {
            continue;
        }
        for (auto& dep : it->second) {
            paths.insert(paths.end(), dep.second.begin(), dep.second.end());
        }
    }
}

bool PropertyExpressionEngine::depsAreTouched() const
{
    for (auto& v : _Deps) {
        // v.second indicates if it is a hidden reference
        if (!v.second && v.first->isTouched()) {
            return true;
        }
    }
    return false;
}

std::string
PropertyExpressionEngine::validateExpression(const ObjectIdentifier& path,
                                             std::shared_ptr<const Expression> expr) const
{
    std::string error;
    ObjectIdentifier usePath(canonicalPath(path));

    if (validator) {
        error = validator(usePath, expr);
        if (!error.empty()) {
            return error;
        }
    }

    // Get document object
    DocumentObject* pathDocObj = usePath.getDocumentObject();
    assert(pathDocObj);

    if (GetApplication().isFineGrainedRecomputeEnabled()) {
        // Fully mimics the else part except for taking into account input properties.
        auto inList = pathDocObj->getInListEx(true);

        std::map<DocumentObject*, bool> depObjects;
        std::map<std::pair<std::string, DocumentObject*>, bool> propDeps;
        expr->getDepObjects(depObjects, nullptr, &propDeps);

        for (const auto& [pair, hidden] : propDeps) {
            auto* docObj = pair.second;
            auto& propName = pair.first;
            if (!hidden && inList.contains(docObj) && !docObj->isInputProperty(propName)) {
                std::stringstream ss;
                ss << "cyclic reference to " << docObj->getFullName() << "." << propName;
                return ss.str();
            }
        }
    }
    else {
        auto inList = pathDocObj->getInListEx(true);
        for (auto& v : expr->getDepObjects()) {
            auto docObj = v.first;
            if (!v.second && inList.contains(docObj)) {
                std::stringstream ss;
                ss << "cyclic reference to " << docObj->getFullName();
                return ss.str();
            }
        }
    }


    // Check for internal document object dependencies

    // Copy current expressions
    ExpressionMap newExpressions = expressions;

    // Add expression in question
    std::shared_ptr<Expression> exprClone(expr->copy());
    newExpressions[usePath].expression = exprClone;

    // Build graph; an exception will be thrown if it is not a DAG
    try {
        boost::unordered_map<int, ObjectIdentifier> revNodes;
        DiGraph g;

        Private::buildGraph(newExpressions, revNodes, g);
    }
    catch (const Base::Exception& e) {
        return e.what();
    }

    return {};
}

void PropertyExpressionEngine::renameExpressions(
    const std::map<ObjectIdentifier, ObjectIdentifier>& paths)
{
    ExpressionMap newExpressions;
    std::map<ObjectIdentifier, ObjectIdentifier> canonicalPaths;

    /* ensure input map uses canonical paths */
    for (const auto& path : paths) {
        canonicalPaths[canonicalPath(path.first)] = path.second;
    }

    for (auto i = expressions.begin(); i != expressions.end(); ++i) {
        auto j = canonicalPaths.find(i->first);

        // Renamed now?
        if (j != canonicalPaths.end()) {
            newExpressions[j->second] = i->second;
        }
        else {
            newExpressions[i->first] = i->second;
        }
    }

    aboutToSetValue();
    expressions = newExpressions;
    for (auto i = expressions.begin(); i != expressions.end(); ++i) {
        expressionChanged(i->first);
    }

    hasSetValue();
}

void PropertyExpressionEngine::renameObjectIdentifiers(
    const std::map<ObjectIdentifier, ObjectIdentifier>& paths)
{
    for (const auto& it : expressions) {
        RenameObjectIdentifierExpressionVisitor<PropertyExpressionEngine> v(*this, paths, it.first);
        it.second.expression->visit(v);
    }
}

void PropertyExpressionEngine::rewriteRetainedObjectIdentifiers(
    const std::map<ObjectIdentifier, ObjectIdentifier>& paths, const DocumentObject&)
{
    std::vector<std::pair<ExpressionInfo*, std::shared_ptr<Expression>>> rewrites;
    for (auto& [identifier, info] : expressions) {
        if (info.expression) {
            std::shared_ptr<Expression> replacement(info.expression->copy());
            RenameRetainedExpressionVisitor visitor(paths, identifier);
            replacement->visit(visitor);
            if (visitor.changed()) {
                rewrites.emplace_back(&info, std::move(replacement));
            }
        }
    }
    for (auto& [info, replacement] : rewrites) {
        info->expression = std::move(replacement);
    }
}

PyObject* PropertyExpressionEngine::getPyObject()
{
    Py::List list;
    for (const auto& it : expressions) {
        Py::Tuple tuple(2);
        tuple.setItem(0, Py::String(it.first.toString()));
        auto expr = it.second.expression;
        tuple.setItem(1, expr ? Py::String(expr->toString()) : Py::None());
        list.append(tuple);
    }
    return Py::new_reference_to(list);
}

void PropertyExpressionEngine::setPyObject(PyObject*)
{
    throw Base::RuntimeError("Property is read-only");
}

/* The policy implemented in the following function is to auto erase binding in
 * case linked object is gone. I think it is better to cause error and get
 * user's attention
 *
void PropertyExpressionEngine::breakLink(App::DocumentObject *obj, bool clear) {
    auto owner = dynamic_cast<App::DocumentObject*>(getContainer());
    if(!owner)
        return;
    if(_Deps.count(obj)==0 && (!clear || obj!=owner || _Deps.empty()))
        return;
    AtomicPropertyChange signaler(*this);
    for(auto it=expressions.begin(),itNext=it;it!=expressions.end();it=itNext) {
        ++itNext;
        const auto &deps = it->second.expression->getDepObjects();
        if(clear) {
            // here means we are breaking all expression, except those that has
            // no depdenecy or self dependency
            if(deps.empty() || (deps.size()==1 && *deps.begin()==owner))
                continue;
        }else if(!deps.count(obj))
            continue;
        auto path = it->first;
        expressions.erase(it);
        expressionChanged(path);
    }
}
*/

bool PropertyExpressionEngine::adjustLink(const std::set<DocumentObject*>& inList)
{
    auto owner = dynamic_cast<App::DocumentObject*>(getContainer());
    if (!owner) {
        return false;
    }
    bool found = false;
    for (auto& v : _Deps) {
        if (inList.contains(v.first)) {
            found = true;
            break;
        }
    }
    if (!found) {
        return false;
    }

    AtomicPropertyChange signaler(*this);
    for (auto& v : expressions) {
        try {
            if (v.second.expression && v.second.expression->adjustLinks(inList)) {
                expressionChanged(v.first);
            }
        }
        catch (Base::Exception& e) {
            std::ostringstream ss;
            ss << "Failed to adjust link for " << owner->getFullName() << " in expression "
               << v.second.expression->toString() << ": " << e.what();
            throw Base::RuntimeError(ss.str());
        }
    }
    return true;
}

void PropertyExpressionEngine::updateElementReference(DocumentObject* feature,
                                                      bool reverse,
                                                      bool notify)
{
    (void)notify;
    if (!feature) {
        unregisterElementReference();
    }
    UpdateElementReferenceExpressionVisitor<PropertyExpressionEngine> v(*this, feature, reverse);
    for (auto& e : expressions) {
        if (e.second.expression) {
            e.second.expression->visit(v);
            if (v.changed()) {
                expressionChanged(e.first);
                v.reset();
            }
        }
    }
    if (feature && v.changed()) {
        auto owner = dynamic_cast<App::DocumentObject*>(getContainer());
        if (owner) {
            owner->onUpdateElementReference(this);
        }
    }
}

bool PropertyExpressionEngine::referenceChanged() const
{
    return false;
}

Property* PropertyExpressionEngine::CopyOnImportExternal(
    const std::map<std::string, std::string>& nameMap) const
{
    std::unique_ptr<PropertyExpressionEngine> engine;
    for (auto it = expressions.begin(); it != expressions.end(); ++it) {
#ifdef BOOST_NO_CXX11_SMART_PTR
        std::shared_ptr<Expression> expr(it->second.expression->importSubNames(nameMap).release());
#else
        std::shared_ptr<Expression> expr(it->second.expression->importSubNames(nameMap));
#endif
        if (!expr && !engine) {
            continue;
        }
        if (!engine) {
            engine = createUnpublishedCopy();
            for (auto it2 = expressions.begin(); it2 != it; ++it2) {
                engine->expressions[it2->first] =
                    ExpressionInfo(std::shared_ptr<Expression>(it2->second.expression->copy()));
            }
        }
        else if (!expr) {
            expr = it->second.expression;
        }
        engine->expressions[it->first] = ExpressionInfo(expr);
    }
    if (!engine) {
        return nullptr;
    }
    engine->validator = validator;
    return engine.release();
}

Property* PropertyExpressionEngine::CopyOnLabelChange(App::DocumentObject* obj,
                                                      const std::string& ref,
                                                      const char* newLabel) const
{
    std::unique_ptr<PropertyExpressionEngine> engine;
    for (auto it = expressions.begin(); it != expressions.end(); ++it) {
#ifdef BOOST_NO_CXX11_SMART_PTR
        std::shared_ptr<Expression> expr(
            it->second.expression->updateLabelReference(obj, ref, newLabel).release());
#else
        std::shared_ptr<Expression> expr(
            it->second.expression->updateLabelReference(obj, ref, newLabel));
#endif
        if (!expr && !engine) {
            continue;
        }
        if (!engine) {
            engine = createUnpublishedCopy();
            for (auto it2 = expressions.begin(); it2 != it; ++it2) {
                ExpressionInfo info;
                if (it2->second.expression) {
                    info.expression = std::shared_ptr<Expression>(it2->second.expression->copy());
                }
                engine->expressions[it2->first] = info;
            }
        }
        else if (!expr) {
            expr = it->second.expression;
        }
        engine->expressions[it->first] = ExpressionInfo(expr);
    }
    if (!engine) {
        return nullptr;
    }
    engine->validator = validator;
    return engine.release();
}

Property* PropertyExpressionEngine::CopyOnLinkReplace(const App::DocumentObject* parent,
                                                      App::DocumentObject* oldObj,
                                                      App::DocumentObject* newObj) const
{
    std::unique_ptr<PropertyExpressionEngine> engine;
    for (auto it = expressions.begin(); it != expressions.end(); ++it) {
#ifdef BOOST_NO_CXX11_SMART_PTR
        std::shared_ptr<Expression> expr(
            it->second.expression->replaceObject(parent, oldObj, newObj).release());
#else
        std::shared_ptr<Expression> expr(
            it->second.expression->replaceObject(parent, oldObj, newObj));
#endif
        if (!expr && !engine) {
            continue;
        }
        if (!engine) {
            engine = createUnpublishedCopy();
            for (auto it2 = expressions.begin(); it2 != it; ++it2) {
                ExpressionInfo info;
                if (it2->second.expression) {
                    info.expression = std::shared_ptr<Expression>(it2->second.expression->copy());
                }
                engine->expressions[it2->first] = info;
            }
        }
        else if (!expr) {
            expr = it->second.expression;
        }
        engine->expressions[it->first] = ExpressionInfo(expr);
    }
    if (!engine) {
        return nullptr;
    }
    engine->validator = validator;
    return engine.release();
}

std::map<App::ObjectIdentifier, const App::Expression*>
PropertyExpressionEngine::getExpressions() const
{
    std::map<App::ObjectIdentifier, const Expression*> res;
    for (auto& v : expressions) {
        res[v.first] = v.second.expression.get();
    }
    return res;
}

void PropertyExpressionEngine::setExpressions(
    std::map<App::ObjectIdentifier, App::ExpressionPtr>&& exprs)
{
    AtomicPropertyChange signaller(*this);
#ifdef BOOST_NO_CXX11_SMART_PTR
    for (auto& v : exprs) {
        setValue(v.first, std::shared_ptr<Expression>(v.second.release()));
    }
#else
    for (auto& v : exprs) {
        setValue(v.first, std::move(v.second));
    }
#endif
}

void PropertyExpressionEngine::onRelabeledDocument(const App::Document& doc)
{
    relabelRetainedDocumentExpressions(doc.getOldLabel(), doc.Label.getStrValue());
}

bool PropertyExpressionEngine::relabelRetainedDocumentExpressions(const std::string& oldLabel,
                                                                 const std::string& newLabel)
{
    RelabelDocumentExpressionVisitor v(oldLabel, newLabel);
    for (auto& e : expressions) {
        if (e.second.expression) {
            e.second.expression->visit(v);
        }
    }
    return true;
}

void PropertyExpressionEngine::onRenameDynamicProperty(const App::Property& prop, const char* oldName)
{
    renameObjectIdentifiers(renamedPropertyIdentifiers(prop, oldName));
}

void PropertyExpressionEngine::onMoveDynamicProperty(const App::Property& prop,
                                                     const DocumentObject& targetObj)
{
    renameObjectIdentifiers(movedPropertyIdentifiers(prop, targetObj));
}

void PropertyExpressionEngine::getLinksTo(std::vector<App::ObjectIdentifier>& identifiers,
                                          App::DocumentObject* obj,
                                          const char* subname,
                                          bool all) const
{
    Expression::DepOption option =
        all ? Expression::DepOption::DepAll : Expression::DepOption::DepNormal;

    App::SubObjectT objT(obj, subname);
    auto sobj = objT.getSubObject();
    auto subElement = objT.getOldElementName();

    for (auto& [expressionId, expressionInfo] : expressions) {
        const auto& deps = expressionInfo.expression->getDeps(option);
        auto it = deps.find(obj);
        if (it == deps.end()) {
            continue;
        }
        auto [docObj, map] = *it;
        for (auto& [key, paths] : map) {
            if (!subname) {
                identifiers.push_back(expressionId);
                break;
            }
            if (std::ranges::any_of(paths, [subname, obj, sobj, &subElement](const auto& path) {
                    if (path.getSubObjectName() == subname) {
                        return true;
                    }

                    App::SubObjectT sobjT(obj, path.getSubObjectName().c_str());
                    return (sobjT.getSubObject() == sobj
                            && sobjT.getOldElementName() == subElement);
                })) {
                identifiers.push_back(expressionId);
            }
        }
    }
}

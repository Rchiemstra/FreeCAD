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
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <map>
#include <thread>
#include <vector>
#if defined(FREECAD_DOCUMENTFILEWRITER_TEST_API)
#include <atomic>
#endif
#include <memory>
#include <mutex>
#include <optional>
#include <boost/graph/topological_sort.hpp>
#include <boost/unordered/unordered_map.hpp>
#include <boost_graph_adjacency_list.hpp>

#include <App/Application.h>
#include <App/Document.h>
#include <App/DocumentObject.h>
#include <App/DocumentObserver.h>
#include <App/private/RecomputeBacklinkTarget.h>
#include <Base/Interpreter.h>
#include <Base/Reader.h>
#include <Base/Tools.h>
#include <Base/Writer.h>
#include <CXX/Objects.hxx>

#include "PropertyExpressionEngine.h"
#include "ExpressionVisitors.h"


FC_LOG_LEVEL_INIT("App", true);

using namespace App;
using namespace Base;
using namespace boost;
namespace sp = std::placeholders;

TYPESYSTEM_SOURCE_ABSTRACT(App::PropertyExpressionContainer, App::PropertyXLinkContainer)

#if defined(FREECAD_DOCUMENTFILEWRITER_TEST_API)
static std::atomic<void (*)()> _withdrawWaitHook {nullptr};
#endif

namespace
{
// Tracks every living PropertyExpressionContainer, including undo/redo
// snapshots. The mutex protects the registry only and is never held while a
// callback runs. A visit works on a snapshot and skips entries that were
// withdrawn in the meantime. An attached owner is held by a document read
// while its callback runs, so it cannot be removed or closed meanwhile.
class ExpressionContainerRegistry
{
    struct Visitor
    {
        std::thread::id thread;
        bool hasRead = false;
        bool operator==(const Visitor&) const = default;
    };

    struct Record
    {
        std::uint64_t serial = 0;
        bool detached = false;
        std::vector<Visitor> visitors;
    };

public:
    void insert(PropertyExpressionContainer* container)
    {
        std::lock_guard lock(mutex);
        auto record = std::make_shared<Record>();
        record->serial = ++lastSerial;
        records[container] = std::move(record);
    }

    // A detached copy is only touched by its own callbacks. Its withdrawal
    // waits for any visit on another thread.
    void markDetached(PropertyExpressionContainer* container)
    {
        std::lock_guard lock(mutex);
        if (const auto found = records.find(container); found != records.end()) {
            found->second->detached = true;
        }
    }

    // Idempotent: the derived destructors withdraw before their state goes.
    void withdraw(PropertyExpressionContainer* container)
    {
        std::optional<Base::PyGILStateRelease> releaseGil;
        std::unique_lock lock(mutex);
        const auto found = records.find(container);
        if (found == records.end()) {
            return;
        }
        const auto record = found->second;
        records.erase(found);
        const auto self = std::this_thread::get_id();
        const auto mayLeave = [&] {
            return std::ranges::all_of(record->visitors, [&](const Visitor& visitor) {
                return visitor.thread == self || (!record->detached && visitor.hasRead);
            });
        };
        if (!mayLeave()) {
            waitForVisitors(lock, releaseGil, mayLeave);
        }
    }

    // A removed owner is not held by a document read, so withdraw every
    // container it owns before its destructor starts and wait for other visitors.
    void withdrawOwner(const PropertyContainer* owner)
    {
        std::vector<PropertyExpressionContainer*> owned;
        owner->visitProperties([&](Property* property) {
            if (auto* container = dynamic_cast<PropertyExpressionContainer*>(property)) {
                owned.push_back(container);
            }
        });
        std::optional<Base::PyGILStateRelease> releaseGil;
        std::unique_lock lock(mutex);
        std::vector<std::shared_ptr<Record>> withdrawn;
        withdrawn.reserve(owned.size());
        for (auto* container : owned) {
            if (const auto found = records.find(container); found != records.end()) {
                withdrawn.push_back(found->second);
                records.erase(found);
            }
        }
        const auto self = std::this_thread::get_id();
        const auto mayLeave = [&] {
            return std::ranges::all_of(withdrawn, [&](const auto& record) {
                return std::ranges::all_of(record->visitors, [&](const Visitor& visitor) {
                    return visitor.thread == self;
                });
            });
        };
        if (!mayLeave()) {
            waitForVisitors(lock, releaseGil, mayLeave);
        }
    }

    // The single path for all callbacks. Containers created during the visit
    // are not visited; withdrawn ones are skipped, also after an address is reused.
    template<typename Callback>
    void visit(const Callback& callback)
    {
        std::vector<std::pair<PropertyExpressionContainer*, std::uint64_t>> entries;
        {
            std::lock_guard lock(mutex);
            entries.reserve(records.size());
            for (const auto& [container, record] : records) {
                entries.emplace_back(container, record->serial);
            }
        }
        for (const auto& [container, serial] : entries) {
            // The owner address is only a key: the owner may be in destruction.
            const DocumentObject* key = nullptr;
            {
                std::lock_guard lock(mutex);
                const auto found = records.find(container);
                if (found == records.end() || found->second->serial != serial) {
                    continue;
                }
                if (!found->second->detached) {
                    key = static_cast<const DocumentObject*>(container->getContainer());
                }
            }
            // Outside the registry mutex: the read takes the document locks.
            std::shared_ptr<DocumentObject> read;
            if (const auto attachment = key ? Internal::recomputeObjectAttachment(key)
                                            : std::nullopt) {
                const std::weak_ptr<Internal::CollaborationServiceLifetimeGate> never;
                if (attachment->lifetimeGate.owner_before(never)
                    || never.owner_before(attachment->lifetimeGate)) {
                    read = DocumentObject::retainAttachedObject(key);
                    if (!read) {
                        continue;  // Removal has begun, or the document is gone.
                    }
                }
            }
            const Visitor entry {std::this_thread::get_id(), static_cast<bool>(read)};
            std::shared_ptr<Record> lease;
            {
                std::lock_guard lock(mutex);
                const auto found = records.find(container);
                if (found == records.end() || found->second->serial != serial) {
                    continue;
                }
                // The address may have been given to a new object meanwhile.
                if (read
                    && static_cast<const PropertyContainer*>(read.get())
                        != container->getContainer()) {
                    continue;
                }
                // Always recorded: a copy may be marked detached during the visit,
                // and unpinned visits must always be waited for on withdrawal.
                lease = found->second;
                lease->visitors.push_back(entry);
            }
            // Declared after the read: the lease ends first, the read last.
            Base::ScopeGuard release([&] { releaseVisit(*lease, entry); });
            callback(*container);
        }
    }

private:
    void releaseVisit(Record& lease, const Visitor& entry)
    {
        std::lock_guard lock(mutex);
        // Remove exactly one entry: visits of one thread may nest.
        const auto self = std::ranges::find(lease.visitors, entry);
        lease.visitors.erase(self);
        released.notify_all();
    }

    void waitForVisitors(std::unique_lock<std::mutex>& lock,
                         std::optional<Base::PyGILStateRelease>& releaseGil,
                         const std::function<bool()>& mayLeave)
    {
        // A caller such as Document::clearUndos() may hold the GIL, while
        // a visiting rename needs it for expression dependency lookups.
        if (Py_IsInitialized() && PyGILState_Check()) {
            releaseGil.emplace();
        }
#if defined(FREECAD_DOCUMENTFILEWRITER_TEST_API)
        // Runs under the registry mutex: it must only notify.
        if (const auto hook = _withdrawWaitHook.load(std::memory_order_acquire)) {
            hook();
        }
#endif
        // A visitor may be blocked on a notification marshalled to the GUI
        // thread. That thread must keep serving those tasks while it waits, or
        // both sides wait for each other. Without a service hook (headless),
        // wait for the release event itself.
        constexpr auto serviceSlice = std::chrono::milliseconds(2);
        const bool onMainThread = MainThreadSignalConfig::isMainThread();
        while (!mayLeave()) {
            if (!onMainThread) {
                released.wait(lock, mayLeave);
                continue;
            }
            lock.unlock();
            const bool serviced = MainThreadSignalConfig::serviceMarshalledTasks(serviceSlice);
            lock.lock();
            if (!serviced) {
                released.wait(lock, mayLeave);
            }
        }
    }

    std::mutex mutex;
    std::condition_variable released;
    std::map<PropertyExpressionContainer*, std::shared_ptr<Record>> records;
    std::uint64_t lastSerial = 0;
};

ExpressionContainerRegistry& expressionContainers()
{
    // Containers can be destroyed during process teardown.
    static auto* registry = new ExpressionContainerRegistry;
    return *registry;
}
}  // namespace

#if defined(FREECAD_DOCUMENTFILEWRITER_TEST_API)
static std::atomic<void (*)()> _beforeUndoSignalConnectHook {nullptr};

namespace App
{
AppExport void registerExpressionContainerUndoConnectTestHook(void (*hook)()) noexcept
{
    _beforeUndoSignalConnectHook.store(hook, std::memory_order_release);
}

AppExport void registerExpressionContainerWithdrawWaitHook(void (*hook)()) noexcept
{
    _withdrawWaitHook.store(hook, std::memory_order_release);
}

// Stands in for the copy a Transaction makes, which cannot be reached here.
AppExport void markExpressionContainerSnapshotForTest(PropertyExpressionContainer& container)
{
    expressionContainers().markDetached(&container);
}
}  // namespace App
#endif

PropertyExpressionContainer::PropertyExpressionContainer()
{
    static std::once_flag registered;
    std::call_once(registered, [] {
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
            expressionContainers().visit([&](PropertyExpressionContainer& entry) {
                auto* container = &entry;
                if (dynamic_cast<PropertyExpressionEngine*>(container)) {
                    return;
                }
                auto* owner = dynamic_cast<DocumentObject*>(container->getContainer());
                if (!owner || !owner->isAttachedToDocument()
                    || owner->getDocument() == &source) {
                    return;
                }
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
            });
        };
#if defined(FREECAD_DOCUMENTFILEWRITER_TEST_API)
        if (const auto hook = _beforeUndoSignalConnectHook.load(std::memory_order_acquire)) {
            hook();
        }
#endif
        fastsignals::scoped_connection undo(GetApplication().signalUndoDocument.connect(onUndo));
        // Ordinary connections do not disconnect when their handles are destroyed.
        relabel.release();
        rename.release();
        move.release();
        undo.release();
    });
    expressionContainers().insert(this);
}

PropertyExpressionContainer::~PropertyExpressionContainer()
{
    // Unregister before the derived expression/link state is destroyed.
    unregisterLabelReferences();
    unregisterElementReference();
    withdrawExpressionContainer();
}

void PropertyExpressionContainer::withdrawExpressionContainer()
{
    expressionContainers().withdraw(this);
}

void PropertyExpressionContainer::withdrawOwner(const PropertyContainer* owner)
{
    expressionContainers().withdrawOwner(owner);
}

void PropertyExpressionContainer::markTransactionSnapshot(Property* copy)
{
    if (auto* container = dynamic_cast<PropertyExpressionContainer*>(copy)) {
        expressionContainers().markDetached(container);
    }
}

void PropertyExpressionContainer::slotRelabelDocument(const App::Document& doc)
{
    // For use a private registry to track all living
    // PropertyExpressionContainer including those inside undo/redo stack,
    // because document relabel is not undoable/redoable.

    if (doc.getOldLabel() != doc.Label.getValue()) {
        expressionContainers().visit([&](PropertyExpressionContainer& prop) {
            prop.onRelabeledDocument(doc);
        });
    }
}

void PropertyExpressionContainer::slotRenameDynamicProperty(const App::Property& prop, const char* oldName)
{
    // ObjectIdentifier paths are App::DocumentObject-scoped. GUI-owned
    // ViewProvider properties share the rename signal but cannot participate
    // in App expression paths.
    if (!dynamic_cast<const App::DocumentObject*>(prop.getContainer())) {
        return;
    }
    expressionContainers().visit([&](PropertyExpressionContainer& container) {
        container.onRenameDynamicProperty(prop, oldName);
    });
}

void PropertyExpressionContainer::slotMoveDynamicProperty(const App::Property& prop,
                                                          const App::DocumentObject& targetObj)
{
    expressionContainers().visit([&](PropertyExpressionContainer& container) {
        container.onMoveDynamicProperty(prop, targetObj);
    });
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


PropertyExpressionEngine::PropertyExpressionEngine()
    : validator(0)
{
    static const auto undoConnection = GetApplication().signalUndoDocument.connect(
        [](const Document& source) {
            // Source deletion retains foreign expression text, but retires its
            // runtime graph. Undo reattaches the source before this signal. The
            // replay admission keeps these owners pinned and locked; rebuild
            // only runtime state, without foreign property mutation callbacks.
            expressionContainers().visit([&](PropertyExpressionContainer& container) {
                auto* engine = dynamic_cast<PropertyExpressionEngine*>(&container);
                auto* owner = engine
                    ? dynamic_cast<DocumentObject*>(engine->getContainer()) : nullptr;
                if (!owner || !owner->isAttachedToDocument()
                    || owner->getDocument() == &source) {
                    return;
                }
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
            });
        });
}

PropertyExpressionEngine::~PropertyExpressionEngine()
{
    // Withdraw before the derived state is destroyed.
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

Property* PropertyExpressionEngine::Copy() const
{
    auto engine = std::make_unique<PropertyExpressionEngine>();

    for (const auto& it : expressions) {
        ExpressionInfo info;
        if (it.second.expression) {
            info.expression = std::shared_ptr<Expression>(it.second.expression->copy());
        }
        engine->expressions[it.first] = info;
    }

    engine->validator = validator;
    Private::copyExternalSources(*this, *engine);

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

    ValueChangeGuard valueChange(*this);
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
            engine = std::make_unique<PropertyExpressionEngine>();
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
            engine = std::make_unique<PropertyExpressionEngine>();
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
            engine = std::make_unique<PropertyExpressionEngine>();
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
    RelabelDocumentExpressionVisitor v(doc);
    for (auto& e : expressions) {
        if (e.second.expression) {
            e.second.expression->visit(v);
        }
    }
}

void PropertyExpressionEngine::onRenameDynamicProperty(const App::Property& prop, const char* oldName)
{
    ObjectIdentifier oldNameId = ObjectIdentifier(prop.getContainer(), std::string(oldName));
    ObjectIdentifier newNameId = ObjectIdentifier(prop);
    const std::map<ObjectIdentifier, ObjectIdentifier> paths = {
        {oldNameId, newNameId},
    };

    renameObjectIdentifiers(paths);
}

void PropertyExpressionEngine::onMoveDynamicProperty(const App::Property& prop,
                                                     const DocumentObject& targetObj)
{
    ObjectIdentifier oldNameId = ObjectIdentifier(prop);
    ObjectIdentifier newNameId = ObjectIdentifier(&targetObj, std::string(prop.getName()));
    const std::map<ObjectIdentifier, ObjectIdentifier> paths = {
        {oldNameId, newNameId},
    };

    renameObjectIdentifiers(paths);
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

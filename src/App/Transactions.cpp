// SPDX-License-Identifier: LGPL-2.1-or-later

/***************************************************************************
 *   Copyright (c) 2011 Jürgen Riegel <juergen.riegel@web.de>              *
 *   Copyright (c) 2011 Werner Mayer <wmayer[at]users.sourceforge.net>     *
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

#include <cassert>

#include <atomic>
#include <Base/Console.h>
#include <Base/Reader.h>
#include <Base/Tools.h>
#include <Base/Writer.h>

#include "Transactions.h"
#include "Document.h"
#include "DocumentCollaborationService.h"
#include "DocumentExecutionLane.h"
#include "DocumentObject.h"
#include "Property.h"
#include "PropertyExpressionEngine.h"
#include "private/DocumentP.h"
#include "private/RecomputeBacklinkTarget.h"


FC_LOG_LEVEL_INIT("App", true, true)

using namespace App;
using namespace std;

TYPESYSTEM_SOURCE(App::Transaction, Base::Persistence)

//**************************************************************************
// Construction/Destruction

Transaction::Transaction(int id)
{
    if (!id) {
        id = getNewID();
    }
    transID = id;
}

void Transaction::withdrawExpressionSnapshots()
{
    for (const auto& entry : _Objects.get<0>()) {
        entry.second->withdrawExpressionSnapshots();
    }
}

Transaction::~Transaction()
{
    // Expression copies may retain owners from other records in this transaction.
    withdrawExpressionSnapshots();
    for (const auto& entry : _Objects.get<0>()) {
        entry.second->_detachedObject.reset();
        delete entry.second;
    }
}

void Transaction::retireDetachedObject(const TransactionalObject* object)
{
    if (object->isDerivedFrom<DocumentObject>()) {
        auto* documentObject = const_cast<DocumentObject*>(static_cast<const DocumentObject*>(object));
        PropertyExpressionContainer::withdrawEmbeddedOwner(documentObject->_recomputeBacklinkTarget);
        {
            std::lock_guard lock(Internal::recomputeBacklinkMutex());
            // The read stays on the native owner thread. Hand it the final
            // retirement so a reentrant history clear can release this record.
            if (auto* read = object->_detachedHistoryRead) {
                read->retireOnExit = true;
                return;
            }
        }
        auto* document = documentObject->getDocument();
        // The outermost creation notification still owns its reference.
        if (document && document->retainRetiredObjectDuringCreationNotification(documentObject)) {
            return;
        }
        // #0003323: link destructors must skip backlinks through already retired peers.
        documentObject->setStatus(ObjectStatus::Destroy, true);
    }
    delete object;
}

namespace
{
thread_local const DocumentObject* detachedHistoryReadObject = nullptr;

class PendingHistoryRewrite final
{
public:
    explicit PendingHistoryRewrite(
        const std::shared_ptr<Internal::CollaborationServiceLifetimeGate>& lifetime)
    {
        std::lock_guard lock(lifetime->mutex);
        if (!lifetime->sealed && lifetime->historyReplayDepth == 0) {
            gate = lifetime;
            ++gate->pendingHistoryRewrites;
        }
    }

    ~PendingHistoryRewrite()
    {
        release();
    }

    void release() noexcept
    {
        if (const auto lifetime = std::exchange(gate, {})) {
            std::lock_guard lock(lifetime->mutex);
            --lifetime->pendingHistoryRewrites;
        }
    }

    PendingHistoryRewrite(const PendingHistoryRewrite&) = delete;
    PendingHistoryRewrite& operator=(const PendingHistoryRewrite&) = delete;
    PendingHistoryRewrite(PendingHistoryRewrite&&) noexcept = default;
    explicit operator bool() const noexcept { return bool(gate); }

private:
    std::shared_ptr<Internal::CollaborationServiceLifetimeGate> gate;
};
}

Internal::HistoryReplayAdmission::HistoryReplayAdmission(Document& document, Mode mode)
{
    if (mode == Mode::Compatibility) {
        document.retryDetachedHistoryRewrites(true);
    }
    const auto lifetime = document.collaborationService().lifetimeGate();
    if (!lifetime) {
        return;
    }
    std::unique_lock lock(lifetime->mutex);
    const auto thread = std::this_thread::get_id();
    if (mode == Mode::Compatibility && lifetime->pendingHistoryRewrites != 0) {
        const bool canRequest = !lifetime->sealed && !document.isCollaborationOwnerThread();
        lock.unlock();
        if (canRequest) {
            const auto lane = DocumentExecutionLane::find(document.collaborationIdentity().instanceId);
            if (lane) {
                try {
                    static_cast<void>(lane->postToOwner([lifetime, expected = &document] {
                        const DocumentCollaborationService::LifecyclePin pin(lifetime,
                            std::optional<const Document*>{expected});
                        if (auto* owner = pin.document()) {
                            owner->retryDetachedHistoryRewrites(true);
                        }
                    }));
                }
                catch (const DocumentWouldBlock&) {
                    // Closing the owner will discard its retained history.
                }
            }
        }
        return;
    }
    if ((mode == Mode::Compatibility && lifetime->sealed)
        || (lifetime->historyReplayDepth != 0 && lifetime->historyReplayThread != thread)) {
        return;
    }
    gate = lifetime;
    gate->historyReplayThread = thread;
    ++gate->historyReplayDepth;
}

Internal::HistoryReplayAdmission::~HistoryReplayAdmission()
{
    release();
}

void Internal::HistoryReplayAdmission::release() noexcept
{
    if (const auto lifetime = std::exchange(gate, {})) {
        std::lock_guard lock(lifetime->mutex);
        if (--lifetime->historyReplayDepth == 0) {
            lifetime->historyReplayThread = {};
        }
    }
}

std::optional<std::future<bool>> Internal::DetachedHistoryObjectRead::post(
    std::weak_ptr<RecomputeBacklinkTarget> target,
    std::shared_ptr<CollaborationServiceLifetimeGate> gate,
    const Document* expectedDocument,
    std::function<void(const DocumentObject&)> visitor, Timing timing)
{
    const DocumentCollaborationService::LifecyclePin pin(gate, std::optional{expectedDocument});
    auto* document = pin.document();
    auto* lane = document ? document->executionLane() : nullptr;
    if (!lane) {
        return std::nullopt;
    }
    std::uint64_t custodyId;
    {
        std::lock_guard lock(recomputeBacklinkMutex());
        const auto owner = target.lock();
        if (!owner || owner->detachedHistoryDocument != document || owner->attached
            || owner->xlinkRetiring) {
            return std::nullopt;
        }
        custodyId = owner->historyCustodyId;
    }
    auto pending = std::make_shared<PendingHistoryRewrite>(gate);
    if (!*pending) {
        return std::nullopt;
    }
    auto completion = std::make_shared<std::promise<bool>>();
    auto result = completion->get_future();
    auto attempt = [target = std::move(target), gate, expectedDocument, custodyId,
                    visitor = std::move(visitor), pending = std::move(pending),
                    completion = std::move(completion), reportedBusy = false]() mutable {
        try {
            const auto owner = target.lock();
            const bool applied = owner && visitOwner(owner, gate, expectedDocument, visitor, custodyId);
            pending->release();
            completion->set_value(applied);
        }
        catch (const DocumentWouldBlock& error) {
            if (!reportedBusy) {
                FC_LOG("Deferred expression history rewrite. Retry history after the edit finishes: "
                       << error.what());
                reportedBusy = true;
            }
            return false;
        }
        catch (...) {
            pending->release();
            completion->set_exception(std::current_exception());
            FC_ERR("Could not apply a queued expression history rewrite");
        }
        return true;
    };
    try {
        static_cast<void>(lane->postToOwner(
            [gate = std::move(gate), expectedDocument, timing, attempt = std::move(attempt)]() mutable {
                const DocumentCollaborationService::LifecyclePin queuedPin(gate,
                    std::optional{expectedDocument});
                auto* ownerDocument = queuedPin.document();
                if (!ownerDocument || !ownerDocument->isCollaborationOwnerThread()) {
                    return;
                }
                ownerDocument->d->detachedHistoryRewrites.emplace_back(
                    timing == Timing::Eager, std::move(attempt));
                ownerDocument->retryDetachedHistoryRewrites(false);
            }));
        return result;
    }
    catch (const DocumentWouldBlock&) {
        return std::nullopt;
    }
}

bool Internal::DetachedHistoryObjectRead::reads(const DocumentObject* object) noexcept
{
    return object && object == detachedHistoryReadObject;
}

bool Internal::DetachedHistoryObjectRead::visit(
    const std::shared_ptr<RecomputeBacklinkTarget>& target,
    const std::shared_ptr<CollaborationServiceLifetimeGate>& gate,
    const Document* expectedDocument,
    const std::function<void(const DocumentObject&)>& visitor)
{
    return visitOwner(target, gate, expectedDocument, visitor, std::nullopt);
}

bool Internal::DetachedHistoryObjectRead::visitOwner(
    const std::shared_ptr<RecomputeBacklinkTarget>& target,
    const std::shared_ptr<CollaborationServiceLifetimeGate>& gate,
    const Document* expectedDocument,
    const std::function<void(const DocumentObject&)>& visitor,
    std::optional<std::uint64_t> custodyId)
{
    const DocumentCollaborationService::LifecyclePin pin(gate, std::optional{expectedDocument});
    auto* document = pin.document();
    if (!document || !document->isCollaborationOwnerThread()) {
        return false;
    }
    std::unique_lock commit(document->collaborationCommitMutex(), std::try_to_lock);
    if (!commit.owns_lock() || document->isPerformingTransaction()
        || document->testStatus(Document::Restoring)) {
        if (custodyId) {
            throw DocumentWouldBlock("The expression history document is editing");
        }
        return false;
    }

    DetachedHistoryObjectRead read;
    document->beginCollaborationStableReadCapture();
    const Base::ScopeGuard finishRead([&] { document->finishCollaborationStableReadCapture(); });
    const DocumentObject* object;
    {
        std::lock_guard lock(recomputeBacklinkMutex());
        if (target->detachedHistoryDocument != document || target->attached || target->xlinkRetiring
            || (custodyId && target->historyCustodyId != *custodyId)) {
            return false;
        }
        object = target->object;
        if (object->getDocument() != document) {
            return false;
        }
        if (!object->_detachedHistoryRead) {
            object->_detachedHistoryRead = &read;
            read.outermostObject = object;
        }
    }
    const auto* previous = std::exchange(detachedHistoryReadObject, object);
    const Base::ScopeGuard restoreObject([&] { detachedHistoryReadObject = previous; });
    visitor(*object);
    return true;
}

Internal::DetachedHistoryObjectRead::~DetachedHistoryObjectRead()
{
    if (!outermostObject) {
        return;
    }
    {
        std::lock_guard lock(recomputeBacklinkMutex());
        assert(outermostObject->_detachedHistoryRead == this);
        outermostObject->_detachedHistoryRead = nullptr;
    }
    if (retireOnExit) {
        Transaction::retireDetachedObject(outermostObject);
    }
}

static std::atomic<int> _TransactionID;

int Transaction::getNewID()
{
    int id = ++_TransactionID;
    if (id) {
        return id;
    }
    // wrap around? really?
    return ++_TransactionID;
}

int Transaction::getLastID()
{
    return _TransactionID;
}

unsigned int Transaction::getMemSize() const
{
    return 0;
}

void Transaction::Save(Base::Writer& /*writer*/) const
{
    assert(0);
}

void Transaction::Restore(Base::XMLReader& /*reader*/)
{
    assert(0);
}

int Transaction::getID() const
{
    return transID;
}

bool Transaction::isEmpty() const
{
    return _Objects.empty();
}

void Transaction::prepareMergeInto(Transaction& parent)
{
    parent._Objects.get<1>().reserve(parent._Objects.size() + _Objects.size());
    for (const auto& entry : _Objects) {
        auto found = parent._Objects.get<1>().find(entry.first);
        if (found != parent._Objects.get<1>().end()) {
            found->second->_PropChangeMap.reserve(found->second->_PropChangeMap.size()
                                                  + entry.second->_PropChangeMap.size());
        }
    }
}

void Transaction::mergeInto(Transaction& parent)
{
    mergeInto(parent, false);
}

void Transaction::mergeInto(Transaction& parent, bool retainCancelledObjects)
{
    if (&parent == this) {
        return;
    }
    prepareMergeInto(parent);
    auto& index = _Objects.get<0>();
    auto& parentIndex = parent._Objects.get<1>();
    for (auto entry = index.begin(); entry != index.end();) {
        auto parentPos = parentIndex.find(entry->first);
        if (parentPos != parentIndex.end()) {
            // The parent already has a record for this object, but the two
            // records can cover different properties of it: TransactionObject
            // only snapshots a property the first time it sees it (see
            // setProperty()), so whichever transaction touched a given
            // property first is the one holding the snapshot undo must
            // restore for that property. Merge the two records property by
            // property instead of discarding this whole nested record.
            auto* nested = entry->second;
            auto* target = parentPos->second;
            // Mirrors TransactionObject::applyChnImpl()'s dispatch order: a
            // move, rename, or addition entry is restored by an earlier
            // branch that never reads the property field, so holding such an
            // entry does not mean the property's *value* is covered by this
            // record.
            auto isValueSnapshot = [](const TransactionObject::PropData& data) {
                return !data.propertyTarget && !data.target && data.nameOrig.empty()
                    && data.property;
            };
            for (auto prop = nested->_PropChangeMap.begin(); prop != nested->_PropChangeMap.end();) {
                auto existing = target->_PropChangeMap.find(prop->first);
                if (existing == target->_PropChangeMap.end()) {
                    // Transfer the preallocated node; final commitment must
                    // not allocate property records after another document commits.
                    auto transfer = prop++;
                    target->_PropChangeMap.insert(nested->_PropChangeMap.extract(transfer));
                }
                else {
                    // The parent already holds a record for this property
                    // id. When both are plain value snapshots the parent's
                    // is the older one and the one undo has to restore.
                    //
                    // A mismatched pair is not automatically a loss. A
                    // parent move record re-homes the property and its value
                    // travels with it, and a parent addition record removes
                    // the property on undo, so in both cases the nested value
                    // snapshot they displace would never have been restored.
                    // A parent rename record is the lossy one: applyChnImpl()
                    // renames and stops, so the nested write is dropped.
                    // Resolving that needs _PropChangeMap to hold more than
                    // one record per property id -- a pre-existing limit this
                    // merge inherits rather than introduces, and one a single
                    // transaction hits too via setProperty() then
                    // renameProperty(). Log it for anyone chasing a lost
                    // value; it is far too common to warn about, since every
                    // spreadsheet recompute that clears a cell range lands
                    // here through removeDynamicProperty().
                    if (isValueSnapshot(prop->second)
                        != isValueSnapshot(existing->second)) {
                        FC_LOG("mergeInto: property record kind mismatch on "
                               << prop->first << ", keeping the parent's");
                    }
                    if (prop->second.restoreSerializedStatus) {
                        existing->second.restoreSerializedStatus = true;
                    }
                    ++prop;
                }
            }
            // The nested record's own lifecycle event still has to be
            // replayed onto the parent's, mirroring the state machine
            // addObjectNew()/addObjectDel() already implement for a single
            // transaction, applied in the order parent-then-nested.
            switch (nested->status) {
            case TransactionObject::Chn:
                // The nested transaction only changed properties. The
                // parent's lifecycle record still describes the merged step.
                break;

            case TransactionObject::New:
                // The nested transaction removed the object, so the merged
                // step removes it too. ~Transaction() reads status and
                // _NameInDocument both to re-add the object on undo and to
                // destroy it when the step is never undone, so dropping the
                // nested record here would orphan the detached object.
                if (target->status == TransactionObject::Del) {
                    // The parent added it and the nested transaction removed
                    // it again: remove the parent's undo action. During
                    // deferred replay the nested removal record must keep
                    // owning the detached object until GUI cleanup finishes.
                    // Retire it here once any active creation notification has returned.
                    parentIndex.erase(parentPos);
                    delete target;
                    if (nested->_detachedObject && !nested->_detachedObject->isAttachedToDocument()) {
                        if (retainCancelledObjects) {
                            ++entry;
                            continue;
                        }
                        nested->withdrawExpressionSnapshots();
                        retireDetachedObject(nested->releaseDetachedObject());
                    }
                    else {
                        static_cast<void>(nested->releaseDetachedObject());
                    }
                }
                else {
                    assert(target->status == TransactionObject::Chn);
                    target->status = TransactionObject::New;
                    target->_NameInDocument = std::move(nested->_NameInDocument);
                    if (nested->_detachedObject) {
                        target->claimDetachedObject(*nested->_detachedObject);
                    }
                }
                break;

            case TransactionObject::Del:
                // The nested transaction added the object. The only
                // consistent pairing is a parent that removed it: the merged
                // step then does neither, and the object is live again, so
                // it must NOT be destroyed. Any other parent status means
                // the object was both pre-existing and newly created, which
                // cannot happen.
                assert(target->status == TransactionObject::New);
                if (target->status == TransactionObject::New) {
                    static_cast<void>(target->releaseDetachedObject());
                    parentIndex.erase(parentPos);
                    delete target;
                }
                break;
            }
            delete nested;
            entry = index.erase(entry);
            continue;
        }
        auto transfer = entry++;
        parent._Objects.get<0>().insert(parent._Objects.get<0>().end(), index.extract(transfer));
    }
}

bool Transaction::hasObject(const TransactionalObject* Obj) const
{
#if BOOST_VERSION < 107500
    return !!_Objects.get<1>().count(Obj);
#else
    return !!_Objects.get<1>().contains(Obj);
#endif
}

bool Transaction::recordsProperty(const TransactionalObject* object,
                                  const char* propertyName) const
{
    if (!object || !propertyName || propertyName[0] == '\0') {
        return false;
    }
    const auto& index = _Objects.get<1>();
    const auto pos = index.find(object);
    if (pos == index.end() || !pos->second) {
        return false;
    }
    const std::string wanted(propertyName);
    for (const auto& entry : pos->second->_PropChangeMap) {
        const auto& data = entry.second;
        if (data.propertyOrig && data.propertyOrig->getName()
            && wanted == data.propertyOrig->getName()) {
            return true;
        }
        if (!data.name.empty() && data.name == wanted) {
            return true;
        }
        if (data.pName && wanted == data.pName) {
            return true;
        }
    }
    return false;
}

bool Transaction::isObjectNew(const TransactionalObject* Obj) const
{
    const auto& index = _Objects.get<1>();
    const auto pos = index.find(Obj);
    return pos != index.end() && pos->second->status == TransactionObject::Del;
}

void Transaction::changeProperty(TransactionalObject* Obj,
                                 std::function<void(TransactionObject* to)> changeFunc)
{
    auto& index = _Objects.get<1>();
    auto pos = index.find(Obj);

    if (pos != index.end()) {
        auto To = pos->second;
        changeFunc(To);
    }
    else if (auto To = TransactionFactory::instance().createTransaction(Obj->getTypeId())) {
        To->status = TransactionObject::Chn;
        index.emplace(Obj, To);
        changeFunc(To);
    }
}

void Transaction::renameProperty(TransactionalObject* Obj, const Property* pcProp, const char* oldName)
{
    changeProperty(Obj, [pcProp, oldName](TransactionObject* to) {
        to->renameProperty(pcProp, oldName);
    });
}

void Transaction::arrangeMoveProperty(TransactionalObject* Obj, const Property* pcProp,
                                      TransactionalObject* target, Property* newProp)
{
    changeProperty(Obj, [pcProp, target, newProp](TransactionObject* to) {
        to->arrangeMoveProperty(pcProp, target, newProp);
    });
}

void Transaction::addOrRemoveProperty(TransactionalObject* Obj, const Property* pcProp, bool add)
{
    changeProperty(Obj, [pcProp, add](TransactionObject* to) {
        to->addOrRemoveProperty(pcProp, add);
    });
}

//**************************************************************************
// separator for other implementation aspects


void Transaction::apply(Document& Doc, bool forward)
{
    applyImpl(Doc, forward, false);
}

void Transaction::applyChecked(Document& Doc, bool forward)
{
    applyImpl(Doc, forward, true);
}

void Transaction::applyImpl(Document& Doc, bool forward, bool propagateErrors)
{
    if (Doc.collaborationLifecycleMutationBlocked()) {
        std::lock_guard lock(Internal::recomputeBacklinkMutex());
        for (const auto& entry : _Objects.get<0>()) {
            const auto* detached = entry.second->_detachedObject.get();
            if (detached && detached->_detachedHistoryRead) {
                throw Base::RuntimeError("Cannot replay while a detached history object is being read");
            }
        }
    }
    std::string errMsg;
    try {
        auto& index = _Objects.get<0>();
        for (auto& info : index) {
            info.second->applyDel(Doc, const_cast<TransactionalObject*>(info.first));
        }
        for (auto& info : index) {
            auto& record = *info.second;
            const Base::ScopeGuard releaseRestoredObject([&] {
                // A creation observer can remove the object again. Its
                // removal record keeps custody when it finishes detached.
                if (record._detachedObject && record._detachedObject->isAttachedToDocument()) {
                    static_cast<void>(record.releaseDetachedObject());
                }
            });
            record.applyNew(Doc, const_cast<TransactionalObject*>(info.first));
        }
        for (auto& info : index) {
            if (propagateErrors) {
                info.second->applyChnChecked(
                    Doc, const_cast<TransactionalObject*>(info.first), forward);
            }
            else {
                info.second->applyChn(
                    Doc, const_cast<TransactionalObject*>(info.first), forward);
            }
        }
    }
    catch (Base::Exception& e) {
        if (propagateErrors) {
            throw;
        }
        e.reportException();
        errMsg = e.what();
    }
    catch (std::exception& e) {
        if (propagateErrors) {
            throw;
        }
        errMsg = e.what();
    }
    catch (...) {
        if (propagateErrors) {
            throw;
        }
        errMsg = "Unknown exception";
    }
    if (!errMsg.empty()) {
        FC_ERR("Exception on " << (forward ? "redo" : "undo") << " '" << Name << "':" << errMsg);
    }
}

namespace
{
std::string detachWithSavedName(TransactionalObject& object)
{
    std::string name;
    if (const auto* documentObject = freecad_cast<const DocumentObject*>(&object)) {
        if (const auto* attachedName = documentObject->getNameInDocument()) {
            name = attachedName;
        }
    }
    const auto* detachedName = object.detachFromDocument();
    if (!detachedName) {
        name.clear();
    }
    else if (name != detachedName) {
        name = detachedName;
    }
    return name;
}
}  // namespace

void Transaction::insertRemovalRecord(TransactionalObject& object, const TransactionalObject* before)
{
    std::unique_ptr<TransactionObject> record(
        TransactionFactory::instance().createTransaction(object.getTypeId()));
    if (!record) {
        return;
    }

    // Allocate the node and make room in the index before detaching the object.
    // Extract the record before calling virtual code so it remains private.
    auto& order = _Objects.get<0>();
    const auto entry = order.insert(order.end(), Info {&object, record.get()});
    if (!entry.second) {
        return;
    }
    auto node = order.extract(entry.first);
    record->_NameInDocument = detachWithSavedName(object);
    record->status = TransactionObject::New;

    auto& index = _Objects.get<1>();
    const auto anchor = before ? index.find(before) : index.end();
    const auto position = anchor != index.end() && anchor->second->status == TransactionObject::New
        ? _Objects.project<0>(anchor) : order.end();
    if (order.insert(position, std::move(node)).inserted) {
        record->claimDetachedObject(object);
        record.release();
    }
}

void Transaction::addObjectNewBefore(TransactionalObject* Obj, const TransactionalObject* before)
{
    auto& index = _Objects.get<1>();
    const auto anchor = before ? index.find(before) : index.end();
    const bool anchorIsRemoval = anchor != index.end() && anchor->second
        && anchor->second->status == TransactionObject::New && before != Obj;
    if (!anchorIsRemoval) {
        addObjectNew(Obj);
        return;
    }

    auto existing = index.find(Obj);
    if (existing != index.end()) {
        // Cancellation and status updates stay in addObjectNew(). If the
        // provider survives that, move it to just before the document object.
        addObjectNew(Obj);
        existing = index.find(Obj);
        if (existing == index.end()) {
            return;
        }
        const auto anchorNow = index.find(before);
        if (anchorNow == index.end()) {
            return;
        }
        auto& sequence = _Objects.get<0>();
        sequence.relocate(_Objects.project<0>(anchorNow), _Objects.project<0>(existing));
        return;
    }

    insertRemovalRecord(*Obj, before);
}

void Transaction::addObjectNew(TransactionalObject* Obj)
{
    auto& index = _Objects.get<1>();
    auto pos = index.find(Obj);
    if (pos != index.end()) {
        if (pos->second->status == TransactionObject::Del) {
            // first remove the item from the container before deleting it
            auto second = pos->second;
            auto first = pos->first;
            index.erase(pos);
            delete second;
            delete first;
        }
        else {
            pos->second->_NameInDocument = detachWithSavedName(*Obj);
            // Publish the removal after detachment and name preparation succeed.
            pos->second->status = TransactionObject::New;
            // move item at the end to make sure the order of removal is kept
            auto& seq = _Objects.get<0>();
            seq.relocate(seq.end(), _Objects.project<0>(pos));
            pos->second->claimDetachedObject(*Obj);
        }
    }
    else {
        insertRemovalRecord(*Obj, nullptr);
    }
}

bool Transaction::cancelObjectNew(const TransactionalObject* Obj)
{
    auto& index = _Objects.get<1>();
    const auto pos = index.find(Obj);
    if (pos == index.end() || pos->second->status != TransactionObject::Del) {
        return false;
    }
    delete pos->second;
    index.erase(pos);
    return true;
}

void Transaction::addObjectDel(const TransactionalObject* Obj)
{
    auto& index = _Objects.get<1>();
    auto pos = index.find(Obj);

    // is it created in this transaction ?
    if (pos != index.end() && pos->second->status == TransactionObject::New) {
        // Reattachment returns custody of the object to the document.
        static_cast<void>(pos->second->releaseDetachedObject());
        delete pos->second;
        index.erase(pos);
    }
    else if (pos != index.end() && pos->second->status == TransactionObject::Chn) {
        pos->second->status = TransactionObject::Del;
    }
    else if (auto To = TransactionFactory::instance().createTransaction(Obj->getTypeId())) {
        To->status = TransactionObject::Del;
        index.emplace(Obj, To);
    }
}

void Transaction::noteSerializedStatus(const TransactionalObject* Obj, const Property* Prop)
{
    if (!Obj || !Prop) {
        return;
    }
    auto& index = _Objects.get<1>();
    auto pos = index.find(Obj);
    if (pos != index.end()) {
        pos->second->noteSerializedStatus(Prop);
    }
}

void Transaction::addObjectChange(const TransactionalObject* Obj, const Property* Prop)
{
    auto& index = _Objects.get<1>();
    auto pos = index.find(Obj);

    if (pos != index.end()) {
        auto To = pos->second;
        To->setProperty(Prop);
    }
    else if (auto To = TransactionFactory::instance().createTransaction(Obj->getTypeId())) {
        To->status = TransactionObject::Chn;
        index.emplace(Obj, To);
        To->setProperty(Prop);
    }
}


//**************************************************************************
//**************************************************************************
// TransactionObject
//++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++

TYPESYSTEM_SOURCE_ABSTRACT(App::TransactionObject, Base::Persistence)

//**************************************************************************
// Construction/Destruction

TransactionObject::TransactionObject() = default;

TransactionObject::~TransactionObject()
{
    withdrawExpressionSnapshots();
    _detachedObject.reset();
}

void TransactionObject::publishDetachedOwnerLocked(const TransactionalObject& object,
                                                        TransactionObject* owner)
{
    object._detachedTransactionOwner = owner;
    if (const auto* feature = freecad_cast<const DocumentObject*>(&object)) {
        auto& target = *feature->_recomputeBacklinkTarget;
        target.detachedHistoryDocument = owner ? feature->_pDoc : nullptr;
        ++target.historyCustodyId;
    }
}

void TransactionObject::claimDetachedObject(const TransactionalObject& object)
{
    std::lock_guard lock(Internal::recomputeBacklinkMutex());
    if (auto* previous = object._detachedTransactionOwner) {
        if (previous == this) {
            return;
        }
        assert(previous->_detachedObject.get() == &object);
        static_cast<void>(previous->_detachedObject.release());
    }
    assert(!_detachedObject);
    _detachedObject.reset(&object);
    publishDetachedOwnerLocked(object, this);
}

const TransactionalObject* TransactionObject::releaseDetachedObject() noexcept
{
    std::lock_guard lock(Internal::recomputeBacklinkMutex());
    auto* object = _detachedObject.release();
    if (object) {
        assert(object->_detachedTransactionOwner == this);
        publishDetachedOwnerLocked(*object, nullptr);
    }
    return object;
}

void TransactionObject::RetireDetachedObject::operator()(const TransactionalObject* object) const
{
    {
        std::lock_guard lock(Internal::recomputeBacklinkMutex());
        publishDetachedOwnerLocked(*object, nullptr);
    }
    if (!object->isAttachedToDocument()) {
        Transaction::retireDetachedObject(object);
    }
}

void TransactionObject::withdrawExpressionSnapshots()
{
    for (const auto& [id, data] : _PropChangeMap) {
        if (data.snapshot) {
            PropertyExpressionContainer::withdrawTransactionSnapshot(data.snapshot.get());
        }
    }
}


void TransactionObject::PropData::captureSnapshot(const Property& original)
{
    auto copy = PropertyExpressionContainer::copyTransactionSnapshot(original);
    retireSnapshot();
    snapshot = std::move(copy);
    property = snapshot.get();
    propertyType = original.getTypeId();
}

void TransactionObject::PropData::retireSnapshot()
{
    if (snapshot) {
        // A registry traversal can still hold a shared reference after the
        // transaction stops owning the copy. Withdraw it at that boundary.
        PropertyExpressionContainer::withdrawTransactionSnapshot(snapshot.get());
        snapshot.reset();
    }
}

void TransactionObject::applyDel(Document& /*Doc*/, TransactionalObject* /*pcObj*/)
{}

void TransactionObject::applyNew(Document& /*Doc*/, TransactionalObject* /*pcObj*/)
{}

void TransactionObject::applyChn(Document& Doc, TransactionalObject* pcObj, bool /* Forward */)
{
    applyChnImpl(Doc, pcObj, false);
}

void TransactionObject::applyChnChecked(Document& Doc,
                                        TransactionalObject* pcObj,
                                        bool /*Forward*/)
{
    applyChnImpl(Doc, pcObj, true);
}

namespace
{

constexpr unsigned long serializedPropertyStatusMask()
{
    return (1UL << Property::ReadOnly) | (1UL << Property::Hidden)
        | (1UL << Property::Transient) | (1UL << Property::Output)
        | (1UL << Property::LockDynamic) | (1UL << Property::Ordered)
        | (1UL << Property::EvalOnRestore) | (1UL << Property::CopyOnChange)
        | (1UL << Property::UserEdit);
}

void restoreSerializedStaticPropertyStatus(Property& live, const Property& snapshot)
{
    if (live.testStatus(Property::PropDynamic)) {
        return;
    }
    const unsigned long liveStatus = live.getStatus();
    const unsigned long snapshotStatus = snapshot.getStatus();
    const unsigned long mask = serializedPropertyStatusMask();
    if (((liveStatus ^ snapshotStatus) & mask) == 0) {
        return;
    }
    // Keep runtime bits from the live property. Restoring the whole word would
    // clear Touched, which Paste has just set.
    const unsigned long merged = (liveStatus & ~mask) | (snapshotStatus & mask);
    live.setStatusValue(merged);
}

}  // namespace

void TransactionObject::applyChnImpl(Document& Doc, TransactionalObject* pcObj, bool propagateErrors)
{
    if (status == New || status == Chn) {
        if (auto* object = freecad_cast<DocumentObject*>(pcObj)) {
            // An observer can remove a restored object before the property
            // replay pass. Its history record still owns it until retirement.
            if (status == New
                && (!object->isAttachedToDocument() || object->getDocument() != &Doc)) {
                if (propagateErrors) {
                    throw Base::RuntimeError("Could not restore a transaction object to its document");
                }
                return;
            }
            if (Document* document = object->getDocument()) {
                for (auto& entry : _PropChangeMap) {
                    const Property* original = entry.second.propertyOrig;
                    // Dynamic entries can refer to retired cell caches. Their
                    // saved schema has a name; never inspect the retired original
                    // just to classify the entry (Copy strips PropDynamic).
                    if (!original || !entry.second.property
                        || !entry.second.name.empty()) {
                        continue;
                    }
                    document->captureInverseTransactionProperty(
                        object, original, entry.second.restoreSerializedStatus);
                }
            }
        }
        // Property change order is not preserved, as it is recursive in nature
        for (auto& v : _PropChangeMap) {
            auto& data = v.second;
            auto prop = const_cast<Property*>(data.propertyOrig);

            if (data.propertyTarget && data.target) {
                // This means we are undoing/redoing a move operation

                if (!data.target->isAttachedToDocument()) {
                    continue;
                }

                auto* obj = freecad_cast<DocumentObject*>(data.target);
                if (obj == nullptr) {
                    continue;
                }
                auto* newTarget = freecad_cast<DocumentObject*>(data.source);

                if (data.propertyTarget->getFullName() == "?") {
                    // This is an entry we should ignore because it was
                    // created to register a change in another document.
                    // The move is handled by the other document.
                    continue;
                }

                obj->moveDynamicProperty(data.propertyTarget, newTarget);
                continue;
            }
            if (!data.nameOrig.empty()) {
                // This means we are undoing/redoing a rename operation
                Property* currentProp = pcObj->getDynamicPropertyByName(data.name.c_str());
                if (!currentProp) {
                    if (propagateErrors) {
                        throw Base::RuntimeError("dynamic property to rename was not found");
                    }
                }
                else if (!pcObj->renameDynamicProperty(currentProp, data.nameOrig.c_str())
                         && propagateErrors) {
                    throw Base::RuntimeError("dynamic property rename failed");
                }
                continue;
            }

            if (!data.property) {
                // here means we are undoing/redoing and property add operation
                auto* currentProp = pcObj->getDynamicPropertyByName(v.second.name.c_str());
                if (!currentProp
                    || (propagateErrors && currentProp->getID() != v.first)) {
                    // A same-name property may already have been restored by
                    // another entry. Do not mistake it for the property whose
                    // addition this entry is undoing.
                    continue;
                }
                const bool wasLocked = currentProp->testStatus(Property::LockDynamic);
                Base::ScopeGuard restoreLock([&, propertyId = currentProp->getID()]() {
                    if (wasLocked) {
                        auto* surviving = pcObj->getDynamicPropertyByName(data.name.c_str());
                        if (surviving && surviving->getID() == propertyId) {
                            surviving->setStatus(Property::LockDynamic, true);
                        }
                    }
                });
                if (wasLocked) {
                    // Preserve the lock in the inverse snapshot before allowing
                    // this transaction to remove the property it added.
                    Doc.captureInverseTransactionProperty(pcObj, currentProp, false);
                    currentProp->setStatus(Property::LockDynamic, false);
                }
                if (!pcObj->removeDynamicProperty(v.second.name.c_str()) && propagateErrors) {
                    throw Base::RuntimeError("dynamic property removal failed");
                }
                continue;
            }

            // getPropertyName() is specially coded to be safe even if prop has
            // been destroyed. We must prepare for the case where user removed
            // a dynamic property but does not recordered as transaction.
            auto name = pcObj->getPropertyName(prop);
            if (!name || (!data.name.empty() && data.name != name)
                || data.propertyType != prop->getTypeId()) {
                // Here means the original property is not found, probably removed
                if (data.name.empty()) {
                    // not a dynamic property, nothing to do
                    if (propagateErrors) {
                        throw Base::RuntimeError("static property to restore was not found");
                    }
                    continue;
                }

                // It is possible for the dynamic property to be removed and
                // restored. But since restoring property is actually creating
                // a new property, the property key inside redo stack will not
                // match. So we search by name first.
                prop = pcObj->getDynamicPropertyByName(data.name.c_str());
                if (prop && propagateErrors && data.propertyType != prop->getTypeId()) {
                    // A checked rollback must restore the recorded dynamic
                    // property schema as well as its value. Spreadsheet
                    // recompute can replace a transient cell property with a
                    // same-name property of another type, which cannot accept
                    // Paste() from the original property snapshot.
                    if (!pcObj->removeDynamicProperty(data.name.c_str())) {
                        throw Base::RuntimeError(
                            "mismatched dynamic property removal failed");
                    }
                    prop = nullptr;
                }
                if (!prop) {
                    // Still not found, re-create the property
                    prop = pcObj->addDynamicProperty(data.propertyType.getName(),
                                                     data.name.c_str(),
                                                     data.group.c_str(),
                                                     data.doc.c_str(),
                                                     data.attr,
                                                     data.readonly,
                                                     data.hidden);
                    if (!prop) {
                        if (propagateErrors) {
                            throw Base::RuntimeError("dynamic property recreation failed");
                        }
                        continue;
                    }
                    // Undo recreation preserves the semantic identity of the
                    // removed dynamic property.  This lets auxiliary native
                    // transaction state resolve it without retaining a raw
                    // pointer and prevents a same-name replacement from being
                    // mistaken for the original property.
                    // addDynamicProperty captured the inverse addition using
                    // the allocated ID. Rebook it under the restored ID before
                    // Paste can capture a second value entry for this property.
                    auto* object = freecad_cast<DocumentObject*>(pcObj);
                    auto* document = object ? object->getDocument() : nullptr;
                    if (document) {
                        document->addOrRemovePropertyOfObject(pcObj, prop, false);
                    }
                    prop->_id = v.first;
                    if (document) {
                        document->addOrRemovePropertyOfObject(pcObj, prop, true);
                    }
                    prop->setStatusValue(data.property->getStatus());
                }
            }

            // Many properties do not bother implement Copy() and accepts
            // derived types just fine in Paste(). So we do not enforce type
            // matching here. But instead, strengthen type checking in all
            // Paste() implementation.
            //
            // if(data.propertyType != prop->getTypeId()) {
            //     FC_WARN("Cannot " << (Forward?"redo":"undo")
            //             << " change of property " << prop->getName()
            //             << " because of type change: "
            //             << data.propertyType.getName()
            //             << " -> " << prop->getTypeId().getName());
            //     continue;
            // }
            try {
                prop->Paste(*data.property);
                if (data.restoreSerializedStatus) {
                    restoreSerializedStaticPropertyStatus(*prop, *data.property);
                }
            }
            catch (Base::Exception& e) {
                if (propagateErrors) {
                    throw;
                }
                e.reportException();
                FC_ERR("exception while restoring " << prop->getFullName() << ": " << e.what());
            }
            catch (std::exception& e) {
                if (propagateErrors) {
                    throw;
                }
                FC_ERR("exception while restoring " << prop->getFullName() << ": " << e.what());
            }
            catch (...) {
                if (propagateErrors) {
                    throw;
                }
            }
        }
    }
}

void TransactionObject::noteSerializedStatus(const Property* prop)
{
    if (!prop) {
        return;
    }
    auto it = _PropChangeMap.find(prop->getID());
    if (it != _PropChangeMap.end()) {
        it->second.restoreSerializedStatus = true;
    }
}

void TransactionObject::setProperty(const Property* pcProp)
{
    auto& data = _PropChangeMap[pcProp->getID()];
    if (!data.property && data.name.empty()) {
        static_cast<DynamicProperty::PropData&>(data) =
            pcProp->getContainer()->getDynamicPropertyData(pcProp);
        data.propertyOrig = pcProp;
        data.captureSnapshot(*pcProp);
    }
}

void TransactionObject::renameProperty(const Property* pcProp, const char* oldName)
{
    if (!pcProp || !pcProp->getContainer()) {
        return;
    }

    auto& data = _PropChangeMap[pcProp->getID()];

    if (data.name.empty()) {
        static_cast<DynamicProperty::PropData&>(data) =
            pcProp->getContainer()->getDynamicPropertyData(pcProp);
    }
    data.nameOrig = oldName;
}

void TransactionObject::arrangeMoveProperty(const Property* pcProp,
                                            TransactionalObject* target,
                                            Property* newProp)
{
    if (!pcProp || !pcProp->getContainer() || !target) {
        return;
    }

    auto& data = _PropChangeMap[pcProp->getID()];
    if (data.name.empty()) {
        static_cast<DynamicProperty::PropData&>(data) =
            pcProp->getContainer()->getDynamicPropertyData(pcProp);
    }

    // the source information
    data.captureSnapshot(*pcProp);
    data.source = pcProp->getContainer();

    // the target information
    data.target = target;
    data.propertyTarget = newProp;
}

void TransactionObject::addOrRemoveProperty(const Property* pcProp, bool add)
{
    (void)add;
    if (!pcProp || !pcProp->getContainer()) {
        return;
    }

    auto& data = _PropChangeMap[pcProp->getID()];
    if (!data.name.empty()) {
        if (!add && !data.property) {
            // this means add and remove the same property inside a single
            // transaction, so they cancel each other out.
            _PropChangeMap.erase(pcProp->getID());
        }
        return;
    }
    if (data.property) {
        data.retireSnapshot();
        data.property = nullptr;
    }
    data.propertyOrig = pcProp;
    static_cast<DynamicProperty::PropData&>(data) =
        pcProp->getContainer()->getDynamicPropertyData(pcProp);
    if (add) {
        data.property = nullptr;
    }
    else {
        data.captureSnapshot(*pcProp);
    }
}

unsigned int TransactionObject::getMemSize() const
{
    return 0;
}

void TransactionObject::Save(Base::Writer& /*writer*/) const
{
    assert(0);
}

void TransactionObject::Restore(Base::XMLReader& /*reader*/)
{
    assert(0);
}

//**************************************************************************
//**************************************************************************
// TransactionDocumentObject
//++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++

TYPESYSTEM_SOURCE_ABSTRACT(App::TransactionDocumentObject, App::TransactionObject)

//**************************************************************************
// Construction/Destruction

/**
 * A constructor.
 * A more elaborate description of the constructor.
 */
TransactionDocumentObject::TransactionDocumentObject() = default;

/**
 * A destructor.
 * A more elaborate description of the destructor.
 */
TransactionDocumentObject::~TransactionDocumentObject() = default;

void TransactionDocumentObject::applyDel(Document& Doc, TransactionalObject* pcObj)
{
    if (status == Del) {
        DocumentObject* obj = static_cast<DocumentObject*>(pcObj);

        // Make sure the backlinks of all linked objects are updated. As the links of the removed
        // object are never set to [] they also do not remove the backlink. But as they are
        // not in the document anymore we need to remove them anyway to ensure a correct graph
        {
            auto list = obj->getOutList();
            for (auto link : list) {
                link->_removeBackLink(obj);
            }
        }

        {
            auto list = obj->getOutListProp();
            for (const auto& [fromObj, fromProp, toObj, toProp] : list) {
                toObj->_removeBackLinkProp(fromProp.c_str(), fromObj, toProp.c_str());
            }
        }

        // simply filling in the saved object
        Doc._removeObject(obj);
    }
}

void TransactionDocumentObject::applyNew(Document& Doc, TransactionalObject* pcObj)
{
    if (status == New) {
        DocumentObject* obj = static_cast<DocumentObject*>(pcObj);
        if (!Doc._addObject(obj, _NameInDocument.c_str())) {
            return;
        }

        // make sure the backlinks of all linked objects are updated
        {
            auto list = obj->getOutList();
            for (auto link : list) {
                link->_addBackLink(obj);
            }
        }

        {
            auto list = obj->getOutListProp();
            for (const auto& [fromObj, fromProp, toObj, toProp] : list) {
                toObj->_addBackLinkProp(fromProp.c_str(), fromObj, toProp.c_str());
            }
        }
    }
}

//**************************************************************************
//**************************************************************************
// TransactionFactory
//++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++

App::TransactionFactory* App::TransactionFactory::self = nullptr;

TransactionFactory& TransactionFactory::instance()
{
    if (!self) {
        self = new TransactionFactory;
    }
    return *self;
}

void TransactionFactory::destruct()
{
    delete self;
    self = nullptr;
}

void TransactionFactory::addProducer(const Base::Type& type, Base::AbstractProducer* producer)
{
    producers[type] = producer;
}

/**
 * Creates a transaction object for the given type id.
 */
TransactionObject* TransactionFactory::createTransaction(const Base::Type& type) const
{
    for (const auto& it : producers) {
        if (type.isDerivedFrom(it.first)) {
            return static_cast<TransactionObject*>(it.second->Produce());
        }
    }

    Base::Console().log("Cannot create transaction object from {}\n", type.getName());
    return nullptr;
}

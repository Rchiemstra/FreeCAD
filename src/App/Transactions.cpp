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
#include "DocumentObject.h"
#include "Property.h"
#include "PropertyExpressionEngine.h"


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

Transaction::~Transaction()
{
    auto& index = _Objects.get<0>();
    // Expression copies may retain their original owner. Withdraw every owned
    // copy before disposing any transaction object or detached owner, including
    // owners belonging to other records. Keep destruction in its usual order:
    // ordinary link copies can depend on that ordering.
    for (const auto& entry : index) {
        entry.second->withdrawExpressionSnapshots();
    }
    for (const auto& It : index) {
        if (It.second->status == TransactionObject::New) {
            // If an object has been removed from the document the transaction
            // status is 'New'. The 'pcNameInDocument' member serves as criterion
            // to check whether the object is part of the document or not.
            // Note, it's possible that the transaction status is 'New' while the
            // object is (again) part of the document. This usually happens when
            // a previous removal is undone.
            // Thus, if the object has been removed, i.e. the status is 'New' and
            // is still not part of the document the object must be destroyed not
            // to cause a memory leak. This usually is the case when the removal
            // of an object is not undone or when an addition is undone.

            if (!It.first->isAttachedToDocument()) {
                bool retained = false;
                if (It.first->isDerivedFrom<DocumentObject>()) {
                    const DocumentObject* obj = static_cast<const DocumentObject*>(It.first);
                    auto* mutableObj = const_cast<DocumentObject*>(obj);
                    if (Document* document = mutableObj->getDocument();
                        document
                        && document->retainRetiredObjectDuringCreationNotification(mutableObj)) {
                        // A creation notification still owns the reference its
                        // observers were given. The document destroys it when
                        // the outermost notification returns.
                        retained = true;
                    }
                    else {
                        // #0003323: Crash when clearing transaction list
                        // It can happen that when clearing the transaction list several objects
                        // are destroyed with dependencies which can lead to dangling pointers.
                        // When setting the 'Destroy' flag of an object the destructors of link
                        // properties don't ry to remove backlinks, i.e. they don't try to access
                        // possible dangling pointers.
                        // An alternative solution is to call breakDependency inside
                        // Document::_removeObject. Make this change in v0.18.
                        mutableObj->setStatus(ObjectStatus::Destroy, true);
                    }
                }
                if (!retained) {
                    delete It.first;
                }
            }
        }
        delete It.second;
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
                    // Ordinary merges still destroy it here.
                    const auto* object = entry->first;
                    parentIndex.erase(parentPos);
                    delete target;
                    if (!object->isAttachedToDocument()) {
                        if (retainCancelledObjects) {
                            ++entry;
                            continue;
                        }
                        nested->withdrawExpressionSnapshots();
                        if (object->isDerivedFrom<DocumentObject>()) {
                            // #0003323: suppress backlink teardown through
                            // dangling peers.
                            const_cast<DocumentObject*>(static_cast<const DocumentObject*>(object))
                                ->setStatus(ObjectStatus::Destroy, true);
                        }
                        delete object;
                    }
                }
                else {
                    assert(target->status == TransactionObject::Chn);
                    target->status = TransactionObject::New;
                    target->_NameInDocument = std::move(nested->_NameInDocument);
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
    std::string errMsg;
    try {
        auto& index = _Objects.get<0>();
        for (auto& info : index) {
            info.second->applyDel(Doc, const_cast<TransactionalObject*>(info.first));
        }
        for (auto& info : index) {
            info.second->applyNew(Doc, const_cast<TransactionalObject*>(info.first));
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

    auto* transactionObject = TransactionFactory::instance().createTransaction(Obj->getTypeId());
    if (!transactionObject) {
        return;
    }
    transactionObject->status = TransactionObject::New;
    transactionObject->_NameInDocument = Obj->detachFromDocument();
    auto& sequence = _Objects.get<0>();
    const auto inserted = sequence.insert(
        _Objects.project<0>(anchor),
        Info {Obj, transactionObject});
    if (!inserted.second) {
        delete transactionObject;
    }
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
            pos->second->status = TransactionObject::New;
            pos->second->_NameInDocument = Obj->detachFromDocument();
            // move item at the end to make sure the order of removal is kept
            auto& seq = _Objects.get<0>();
            seq.relocate(seq.end(), _Objects.project<0>(pos));
        }
    }
    else if (auto To = TransactionFactory::instance().createTransaction(Obj->getTypeId())) {
        To->status = TransactionObject::New;
        To->_NameInDocument = Obj->detachFromDocument();
        index.emplace(Obj, To);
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
        // remove completely from transaction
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
}

void TransactionObject::withdrawExpressionSnapshots()
{
    for (const auto& [id, data] : _PropChangeMap) {
        if (data.snapshot) {
            PropertyExpressionContainer::withdrawTransactionSnapshot(data.snapshot.get());
        }
    }
}

void TransactionObject::PropData::SnapshotDeleter::operator()(Property* property) const
{
    // Transaction records own these copies; borrowed live properties never
    // enter this deleter. Withdraw before the most-derived destructor runs.
    PropertyExpressionContainer::withdrawTransactionSnapshot(property);
    delete property;
}

void TransactionObject::PropData::captureSnapshot(const Property& original)
{
    std::shared_ptr<Property> copy(original.Copy(), SnapshotDeleter {});
    retireSnapshot();
    snapshot = std::move(copy);
    property = snapshot.get();
    PropertyExpressionContainer::markTransactionSnapshot(snapshot);
    propertyType = original.getTypeId();
    property->setStatusValue(original.getStatus());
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
        Doc._addObject(obj, _NameInDocument.c_str());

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

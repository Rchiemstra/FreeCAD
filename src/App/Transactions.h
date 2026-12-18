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


#pragma once

#include <cstdint>
#include <functional>
#include <future>
#include <memory>
#include <optional>
#include <unordered_map>
#include <Base/Factory.h>
#include <Base/Persistence.h>
#include <App/PropertyContainer.h>
#include "TransactionDefs.h"

#include <boost/multi_index_container.hpp>
#include <boost/multi_index/hashed_index.hpp>
#include <boost/multi_index/sequenced_index.hpp>
#include <boost/multi_index/member.hpp>
#include <boost/multi_index/mem_fun.hpp>

namespace bmi = boost::multi_index;

namespace App
{

class Document;
class DocumentObject;
class Property;
class Transaction;
class TransactionObject;
class TransactionalObject;
namespace Internal
{
class PreparedLabelReferenceUpdates;
struct CollaborationServiceLifetimeGate;
struct RecomputeBacklinkTarget;

// Replay acquires this before changing any transaction stack. The same
// thread can enter recursively for a range or a coordinated group.
class HistoryReplayAdmission final
{
public:
    enum class Mode { Compatibility, RequiredRollback };

    explicit HistoryReplayAdmission(Document& document, Mode mode = Mode::Compatibility);
    ~HistoryReplayAdmission();
    HistoryReplayAdmission(const HistoryReplayAdmission&) = delete;
    HistoryReplayAdmission& operator=(const HistoryReplayAdmission&) = delete;

    [[nodiscard]] explicit operator bool() const noexcept { return bool(gate); }
    void release() noexcept;

private:
    std::shared_ptr<CollaborationServiceLifetimeGate> gate;
};

// A detached object remains under its native owner's control for the entire
// synchronous callback. The outermost read can accept a pending retirement.
class AppExport DetachedHistoryObjectRead final
{
public:
    static bool visit(const std::shared_ptr<RecomputeBacklinkTarget>& target,
                      const std::shared_ptr<CollaborationServiceLifetimeGate>& gate,
                      const Document* expectedDocument,
                      const std::function<void(const DocumentObject&)>& visitor);
    // Own the pending admission until the owner runs the callback or the lane
    // drops the work. The caller must pass a visitor with owned input values.
    enum class Timing { Eager, BeforeReplay };
    [[nodiscard]] static std::optional<std::future<bool>> post(
        std::weak_ptr<RecomputeBacklinkTarget> target,
        std::shared_ptr<CollaborationServiceLifetimeGate> gate,
        const Document* expectedDocument,
        std::function<void(const DocumentObject&)> visitor, Timing timing = Timing::Eager);
    [[nodiscard]] static bool reads(const DocumentObject* object) noexcept;

private:
    friend class App::Transaction;
    static bool visitOwner(const std::shared_ptr<RecomputeBacklinkTarget>& target,
                           const std::shared_ptr<CollaborationServiceLifetimeGate>& gate,
                           const Document* expectedDocument,
                           const std::function<void(const DocumentObject&)>& visitor,
                           std::optional<std::uint64_t> custodyId);
    DetachedHistoryObjectRead() = default;
    ~DetachedHistoryObjectRead();
    DetachedHistoryObjectRead(const DetachedHistoryObjectRead&) = delete;
    DetachedHistoryObjectRead& operator=(const DetachedHistoryObjectRead&) = delete;

    const TransactionalObject* outermostObject = nullptr;
    bool retireOnExit = false;
};
}

/**
 * @brief A class that represents an atomic transaction of the document.
 *
 * A transaction can contain multiple actions.  These actions are represented
 * by TransactionObject objects.  Actions can be on objects: adding one,
 * removing one, or changing one.  It can also be on properties: adding one or
 * removing one.
 */
class AppExport Transaction: public Base::Persistence
{
    TYPESYSTEM_HEADER_WITH_OVERRIDE();


public:
    /**
     * @brief Construct a transaction.
     *
     * @param[in] id: The transaction id. If zero, then it will be generated
     * automatically as a monotonically increasing index across the entire
     * application. Users can pass in a transaction id to group multiple
     * transactions from different document, so that they can be undone/redone
     * together.
     */
    explicit Transaction(int id = NullTransaction);

    ~Transaction() override;

    /**
     * @brief Apply the content of this transaction to the document.
     *
     * @param[in] Doc The document to apply the transaction to.
     * @param[in] forward If true, apply the transaction; otherwise, undo it.
     */
    void apply(Document& Doc, bool forward);

    /**
     * Apply this transaction and propagate every restore failure.
     *
     * Ordinary undo/redo retains the historical logging behavior of apply().
     * Collaboration rollback uses this checked path because a silently partial
     * restore cannot satisfy atomic commit semantics.
     */
    void applyChecked(Document& Doc, bool forward);

    /// The UTF-8 name of the transaction
    std::string Name;

    unsigned int getMemSize() const override;
    void Save(Base::Writer& writer) const override;
    void Restore(Base::XMLReader& reader) override;

    /// Get the transaction ID of this transaction.
    int getID() const;

    /// Generate a new unique transaction ID.
    static int getNewID();

    /// Get the last transaction ID.
    static int getLastID();

    /// Check if the transaction list is empty.
    bool isEmpty() const;

    /**
     * @brief Check if this object is used in a transaction.
     *
     * @param[in] Obj The object to check.
     * @return true if the object is used in a transaction; otherwise false.
     */
    bool hasObject(const TransactionalObject* Obj) const;

    /// True when this transaction snapshots \a propertyName on \a object.
    bool recordsProperty(const TransactionalObject* object, const char* propertyName) const;

    /**
     * @brief Check whether the live object was introduced by this transaction.
     *
     * A newly attached object is stored internally as a deletion action because
     * reversing the transaction removes it.  This query exposes that semantic
     * state without making callers depend on TransactionObject's private
     * representation.
     *
     * @param[in] Obj The live object to check.
     * @return true if undoing this transaction removes the object.
     */
    bool isObjectNew(const TransactionalObject* Obj) const;

    /**
     * @brief Record renaming a property.
     *
     * @param[in] Obj The object of which the property to rename.
     * @param[in] pcProp The property with a new name.
     * @param[in] oldName The old name of the property.
     */
    void renameProperty(TransactionalObject* Obj, const Property* pcProp, const char* oldName);

    /**
     * @brief Arrange moving a property.
     *
     * @param[in] Obj The object from which the property is moved.
     * @param[in] pcProp The property that is moved.
     * @param[in] target The object to which the property is moved.
     * @param[in] newProp The new property that represents the moved property.
     */
    void arrangeMoveProperty(
        TransactionalObject* Obj,
        const Property* pcProp,
        TransactionalObject* target,
        Property* newProp
    );

    /**
     * @brief Record adding or removing a property from an object.
     *
     * @param[in] Obj The object to add or remove the property from.
     * @param[in] pcProp The property to add or remove.
     * @param[in] add If true, add the property; otherwise, remove it.
     */
    void addOrRemoveProperty(TransactionalObject* Obj, const Property* pcProp, bool add);

    /**
     * @brief Record adding a new object to the transaction.
     *
     * @param[in] Obj The object to add.
     */
    void addObjectNew(TransactionalObject* Obj);

    /**
     * @brief Drop a pending addition record without deleting the object.
     *
     * Used when an object is removed while its creation notification is still
     * running: the creation record must not resurrect it, but the document has
     * to keep the object alive until the notification returns. Unlike
     * addObjectNew() this leaves ownership of \a Obj with the caller.
     *
     * @return true when a pending addition record was dropped, false when the
     * object had no such record.
     */
    bool cancelObjectNew(const TransactionalObject* Obj);

    /**
     * @brief Record Obj as removed, immediately before an object already removed.
     *
     * Undo restores removed objects in sequence order. A view provider has to
     * be restored before its document object. A deferred removal signal runs
     * after that object is already recorded, so appending the provider would
     * restore the object first and leak a second provider. When @p before is
     * not a removal record, this appends like addObjectNew().
     */
    void addObjectNewBefore(TransactionalObject* Obj, const TransactionalObject* before);

    /**
     * @brief Record removing an object from the transaction.
     *
     * @param[in] Obj The object to remove.
     */
    void addObjectDel(const TransactionalObject* Obj);

    /**
     *@brief Record changing an object in the transaction.
     *
     * @param[in] Obj The object to change.
     * @param[in] Prop The property that is changed.
     */
    void addObjectChange(const TransactionalObject* Obj, const Property* Prop);
    void noteSerializedStatus(const TransactionalObject* Obj, const Property* Prop);

    /**
     * @brief Fold this transaction's records into an enclosing one.
     *
     * Used when a nested transaction finishes and its work must become part of
     * the transaction that was already open, so the two undo as one step.
     *
     * Merging is per property, not per record. The two transactions can
     * have recorded the same object for different properties, so a record
     * the parent already holds is merged into rather than dropped: every
     * property snapshot the parent lacks moves across, and one it already
     * has is kept, that snapshot being the older one and the state undo
     * has to restore. Ownership of each moved snapshot moves with it, so
     * this transaction no longer destroys what the parent now owns.
     *
     * @param[in,out] parent The enclosing transaction to fold into.
     */
    void prepareMergeInto(Transaction& parent);
    void mergeInto(Transaction& parent);

    /** Fold records into parent, leaving cancelled detached objects owned by
     * this transaction when replay must precede their destruction. */
    void mergeInto(Transaction& parent, bool retainCancelledObjects);

private:
    friend class Document;
    friend class TransactionObject;
    friend class Internal::DetachedHistoryObjectRead;
    friend class Internal::PreparedLabelReferenceUpdates;

    void withdrawExpressionSnapshots();
    void applyImpl(Document& doc, bool forward, bool propagateErrors);
    void insertRemovalRecord(TransactionalObject& object, const TransactionalObject* before);
    static void retireDetachedObject(const TransactionalObject* object);

    void changeProperty(TransactionalObject* Obj,
                        std::function<void(TransactionObject* to)> changeFunc);

private:
    int transID;
    using Info = std::pair<const TransactionalObject*, TransactionObject*>;
    bmi::multi_index_container<
        Info,
        bmi::indexed_by<
            bmi::sequenced<>,
            bmi::hashed_unique<bmi::member<Info, const TransactionalObject*, &Info::first>>>>
        _Objects;
};

/**
 * @brief Class that represents an entry for an object in a Transaction.
 *
 * This class is used to store the information about the object and its
 * properties.  It should not be confused with the TransactionalObject class
 * that is a base class that contains functionality for a DocumentObject
 * regarding transactions.
 */
class AppExport TransactionObject: public Base::Persistence
{
    TYPESYSTEM_HEADER_WITH_OVERRIDE();

public:
    TransactionObject();

    ~TransactionObject() override;

    /**
     * @brief Apply the transaction that adds a new object to the document.
     *
     * @param[in,out] doc The document to apply the transaction to.
     * @param[in,out] obj The object that is added in the transaction.
     */
    virtual void applyNew(Document& doc, TransactionalObject* obj);

    /**
     * @brief Apply the transaction that removes an object from the document.
     *
     * @param[in,out] doc The document to apply the transaction to.
     * @param[in,out] obj The object that is removed in the transaction.
     */
    virtual void applyDel(Document& doc, TransactionalObject* obj);

    /**
     * @brief Apply the transaction that changes an object in the document.
     *
     * @param[in,out] doc The document to apply the transaction to.
     * @param[in,out] obj The object that is changed in the transaction.
     * @param[in] forward If true, apply the transaction; otherwise, undo it.
     */
    virtual void applyChn(Document& doc, TransactionalObject* obj, bool forward);

    /** Checked counterpart used only by Transaction::applyChecked(). */
    void applyChnChecked(Document& doc, TransactionalObject* obj, bool forward);

    /**
     * @brief Set the property of the object that is affected by the transaction.
     *
     * @param[in] prop The property that is affected by the transaction.
     */
    void setProperty(const Property* prop);
    void noteSerializedStatus(const Property* prop);

    /**
     * @brief Rename a property.
     *
     * @param[in] pcProp The property with the new name.
     * @param[in] oldName The old name of the property.
     */
    void renameProperty(const Property* pcProp, const char* oldName);

    /**
     * @brief Arrange moving a property.
     *
     * @param[in] pcProp The property that is moved.
     * @param[in] target The object to which the property is moved.
     * @param[in] newProp The property that represents the moved property.
     */
    void arrangeMoveProperty(const Property* pcProp, TransactionalObject* target, Property* newProp);

    /**
     * @brief Add or remove a property from the object.
     *
     * @param[in] prop The property to add or remove.
     * @param[in] add If true, add the property; otherwise, remove it.
     */
    void addOrRemoveProperty(const Property* prop, bool add);

    unsigned int getMemSize() const override;
    void Save(Base::Writer& writer) const override;
    void Restore(Base::XMLReader& reader) override;

    friend class Transaction;

private:
    // The backlink mutex also guards the attachment token seen by readers.
    static void publishDetachedOwnerLocked(const TransactionalObject& object, TransactionObject* owner);
    void claimDetachedObject(const TransactionalObject& object);
    const TransactionalObject* releaseDetachedObject() noexcept;

    struct RetireDetachedObject
    {
        void operator()(const TransactionalObject* object) const;
    };

    // The removal record owns the object until retirement or reattachment.
    std::unique_ptr<const TransactionalObject, RetireDetachedObject> _detachedObject;

protected:
    /// The status of the transaction object.
    enum Status
    {
        New, ///< A new object is added to the document.
        Del, ///< An object is deleted from the document.
        Chn ///< An object is changed in the document.
    } status {New};

    /// Struct to maintain property information.
    struct PropData: DynamicProperty::PropData
    {
        // DynamicProperty::PropData::property is also used for borrowed live
        // properties (for example during a rename). Only this member owns a
        // transaction copy. Map node transfers carry the ownership with the
        // record, while the inherited pointer remains the replay view.
        void captureSnapshot(const Property& original);
        void retireSnapshot();
        std::shared_ptr<Property> snapshot;
        Base::Type propertyType;
        const Property* propertyOrig = nullptr;
        // for property renaming
        std::string nameOrig;
        // for property moving
        Property* propertyTarget = nullptr;
        TransactionalObject* target = nullptr;
        PropertyContainer* source = nullptr;
        // Set when this transaction changed persisted status bits. Undo/redo
        // restores those bits. A value-only snapshot keeps them untouched.
        bool restoreSerializedStatus = false;
    };

    /// A map to maintain the properties of the object.
    std::unordered_map<int64_t, PropData> _PropChangeMap;

    /// The name of the object in the document.
    std::string _NameInDocument;

private:
    void withdrawExpressionSnapshots();
    void applyChnImpl(Document& Doc, TransactionalObject* obj, bool propagateErrors);
};

/**
 * @brief Class that represents an entry for a document object in a transaction.
 */
class AppExport TransactionDocumentObject: public TransactionObject
{
    TYPESYSTEM_HEADER_WITH_OVERRIDE();

public:
    TransactionDocumentObject();

    ~TransactionDocumentObject() override;

    void applyNew(Document& Doc, TransactionalObject* pcObj) override;
    void applyDel(Document& Doc, TransactionalObject* pcObj) override;
};

/**
 * @brief Class that represents a factory for creating transaction objects.
 *
 * This class is used to create transaction objects for different types of
 * transactions.
 */
class AppExport TransactionFactory
{
public:
    /// Get the singleton instance of the TransactionFactory.
    static TransactionFactory& instance();

    /// Destruct the singleton instance of the TransactionFactory.
    static void destruct();

    /**
     * @brief Create a transaction object for the given type.
     *
     * @param[in] type The type of the transaction object to create.
     * @return A pointer to the created transaction object.
     */
    TransactionObject* createTransaction(const Base::Type& type) const;

    /**
     * @brief Add a producer for a transaction object.
     *
     * @param[in] type The type id of the transaction object.
     * @param[in,out] producer The producer to add.
     */
    void addProducer(const Base::Type& type, Base::AbstractProducer* producer);

private:
    static TransactionFactory* self;
    std::map<Base::Type, Base::AbstractProducer*> producers;

    TransactionFactory() = default;
    ~TransactionFactory() = default;
};

/**
 * @brief Class that represents a producer for creating transaction objects.
 *
 * @tparam CLASS The class of the transaction object to produce.
 */
template<class CLASS>
class TransactionProducer: public Base::AbstractProducer
{
public:
    /**
     * @brief Construct a transaction producer.
     *
     * @param[in] type The type of the transaction object.
     */
    explicit TransactionProducer(const Base::Type& type)
    {
        TransactionFactory::instance().addProducer(type, this);
    }

    ~TransactionProducer() override = default;

    /// Creates an instance of the specified transaction object.
    void* Produce() const override
    {
        return (new CLASS);
    }
};

}  // namespace App

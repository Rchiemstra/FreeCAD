// SPDX-License-Identifier: LGPL-2.1-or-later

/***************************************************************************
 *   Copyright (c) 2002 Jürgen Riegel <juergen.riegel@web.de>              *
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
#include <array>
#include <tuple>

#include <atomic>
#include <Base/Tools.h>
#include <Base/Writer.h>
#include <CXX/Objects.hxx>

#include "Property.h"
#include "PropertyTouchPublication.h"
#include "Document.h"
#include "private/CollaborationStructuralMutationRecorder.h"
#include "private/DocumentP.h"
#include "ObjectIdentifier.h"
#include "PropertyContainer.h"
#include "DocumentObject.h"
#include "MutationClassification.h"
#include "PropertyLinks.h"
#include "PropertyStandard.h"

using namespace App;

namespace
{

thread_local const Property* suppressedTouchPublication = nullptr;

struct PendingWriterSpan
{
    const App::Property* property {nullptr};
    std::shared_ptr<App::DocumentWriterGate> gate;
    std::size_t sequence {0};
};

struct WriterSpanThreadState
{
    std::vector<PendingWriterSpan> pending;
    std::size_t nextSequence {0};
};

WriterSpanThreadState& writerSpanThreadState()
{
    thread_local WriterSpanThreadState state;
    return state;
}

void releaseWriterSpanGate(const std::shared_ptr<App::DocumentWriterGate>& gate) noexcept
{
    std::lock_guard lock(gate->mutex);
    --gate->activeWriterSpans;
}

void releaseLatestWriterSpan(const App::Property* property) noexcept
{
    auto& pending = writerSpanThreadState().pending;
    for (auto it = pending.end(); it != pending.begin();) {
        --it;
        if (it->property == property) {
            auto gate = std::move(it->gate);
            pending.erase(it);
            releaseWriterSpanGate(gate);
            return;
        }
    }
}

void releaseWriterSpansSince(const App::Property* property,
                             const std::size_t firstSequence) noexcept
{
    auto& pending = writerSpanThreadState().pending;
    for (auto it = pending.end(); it != pending.begin();) {
        --it;
        if (it->property == property && it->sequence >= firstSequence) {
            auto gate = std::move(it->gate);
            pending.erase(it);
            releaseWriterSpanGate(gate);
        }
    }
}

// Touch is the only event PropertyTouchPublicationSuppressor may skip.
// Value (including purgeTouched) and status stay publishable for that
// same property. Classification is unchanged: status is structural.
enum class PropertyPublication
{
    Touch,
    Value,
    Status,
};

void publishPropertyMutation(Property& property, PropertyPublication publication)
{
    const bool structural = publication == PropertyPublication::Status;
    auto* container = property.getContainer();
    auto* document = documentFromPropertyContainer(container);
    if (!document) {
        return;
    }

    MutationClassificationInput input;
    input.source = structural ? CollaborationMutationSource::PropertyStatus
                              : CollaborationMutationSource::PropertyValue;
    input.mutationKind = structural ? MutationKind::StructuralProperty
                                    : MutationKind::PropertyWrite;
    input.propertyName = property.getName();
    input.propertyFamily = CollaborationPropertyFamily::NotApplicable;
    if (!structural) {
        if (property.isDerivedFrom(PropertyLinkBase::getClassTypeId())) {
            input.propertyFamily = CollaborationPropertyFamily::Link;
        }
        else {
            const auto type = property.getTypeId();
            const bool exactModelValue = type == PropertyBool::getClassTypeId()
                || type == PropertyInteger::getClassTypeId()
                || type == PropertyFloat::getClassTypeId()
                || type == PropertyString::getClassTypeId();
            input.propertyFamily = exactModelValue ? CollaborationPropertyFamily::ModelValue
                                                   : CollaborationPropertyFamily::Unknown;
        }
    }

    if (const auto* object = dynamic_cast<const DocumentObject*>(container)) {
        // Undo retains removed objects with their former Document pointer so
        // they can be restored.  Mutating such detached storage is not a live
        // document mutation and has neither a document name nor a revision
        // identity to publish.
        if (!object->isAttachedToDocument() || object->getDocument() != document
            || !document->containsObject(object)) {
            return;
        }
        input.containerKind = CollaborationContainerKind::DocumentObject;
        input.objectName = object->getNameInDocument();
        input.stableObjectIdentity = document->collaborationObjectIdentity(*object);
    }
    else if (dynamic_cast<const Document*>(container)) {
        input.containerKind = CollaborationContainerKind::Document;
    }
    const auto effects = classifyMutation(input);
    document->recordCollaborationAtomicPresentationEffects(effects, &property);
    if (structural || input.propertyFamily == CollaborationPropertyFamily::Link) {
        Internal::CollaborationStructuralMutationRecorder::record(*document, effects);
    }
    // Audit above still records the mutation. Only the synthetic touch
    // is unpublished; document-level suppression still covers every caller.
    if ((publication == PropertyPublication::Touch && suppressedTouchPublication == &property)
        || document->collaborationRevisionPublicationSuppressed(&property)) {
        return;
    }
    static_cast<void>(document->collaborationRevisions().publish(effects));
}

}  // namespace

PropertyTouchPublicationSuppressor::PropertyTouchPublicationSuppressor(
    const Property& property) noexcept
    : _previous(suppressedTouchPublication)
{
    suppressedTouchPublication = &property;
}

PropertyTouchPublicationSuppressor::~PropertyTouchPublicationSuppressor()
{
    suppressedTouchPublication = _previous;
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

void capturePersistedStaticStatus(Property& property,
                                  Document& document,
                                  unsigned long oldStatus,
                                  unsigned long newStatus)
{
    if (property.testStatus(Property::PropDynamic)) {
        return;
    }
    if (((oldStatus ^ newStatus) & serializedPropertyStatusMask()) == 0) {
        return;
    }
    auto* object = dynamic_cast<DocumentObject*>(property.getContainer());
    if (!object || object->getDocument() != &document) {
        return;
    }
    document.captureActiveTransactionProperty(object, &property);
}

}  // namespace


//**************************************************************************
//**************************************************************************
// Property
//++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++

TYPESYSTEM_SOURCE_ABSTRACT(App::Property, Base::Persistence)

//**************************************************************************
// Construction/Destruction

static std::atomic<int64_t> _PropID;

// Here is the implementation! Description should take place in the header file!
Property::Property()
    : _id(++_PropID)
{}

Property::~Property()
{
    releaseWriterSpansSince(this, 0);
}

Property::ValueChangeGuard::ValueChangeGuard(const Property& property)
    : ValueChangeGuard(&property)
{}

Property::ValueChangeGuard::ValueChangeGuard(const Property* property)
    : _property(property)
    , _firstSequence(writerSpanThreadState().nextSequence)
{}

Property::ValueChangeGuard::~ValueChangeGuard() noexcept
{
    if (_property) {
        releaseWriterSpansSince(_property, _firstSequence);
    }
}

const char* Property::getName() const
{
    return myName ? myName : "";
}

bool Property::hasName() const
{
    return isValidName(myName);
}

bool Property::isValidName(const char* name)
{
    return !Base::Tools::isNullOrEmpty(name);
}

std::string Property::getFullName() const
{
    std::string name;
    if (myName) {
        if (father) {
            name = father->getFullName() + ".";
        }
        else {
            name = "?.";
        }
        name += myName;
    }
    else {
        return "?";
    }
    return name;
}

std::string Property::getFileName(const char* postfix, const char* prefix) const
{
    std::ostringstream ss;
    if (prefix) {
        ss << prefix;
    }
    if (!myName) {
        ss << "Property";
    }
    else {
        std::string name = getFullName();
        auto pos = name.find('#');
        if (pos == std::string::npos) {
            ss << name;
        }
        else {
            ss << (name.c_str() + pos + 1);
        }
    }
    if (postfix) {
        ss << postfix;
    }
    return ss.str();
}

// clang-format off
static constexpr auto mapProps = std::to_array<std::tuple<Property::Status, PropertyType>>({
    {App::Property::PropReadOnly,    Prop_ReadOnly},
    {App::Property::PropHidden,      Prop_Hidden},
    {App::Property::PropInput,       Prop_Input},
    {App::Property::PropOutput,      Prop_Output},
    {App::Property::PropTransient,   Prop_Transient},
    {App::Property::PropNoRecompute, Prop_NoRecompute},
    {App::Property::PropNoPersist,   Prop_NoPersist}
});
// clang-format on

short Property::getType() const
{
    short type = 0;
    for (const auto& [propertyStatus, propertyType] : mapProps) {
        if (testStatus(propertyStatus)) {
            type |= propertyType;
        }
    }
    return type;
}

void Property::syncType(unsigned type)
{
    for (const auto& [propertyStatus, propertyType] : mapProps) {
        if (type & propertyType) {
            StatusBits.set((size_t)propertyStatus);
        }
    }
}

const char* Property::getGroup() const
{
    return father->getPropertyGroup(this);
}

const char* Property::getDocumentation() const
{
    return father->getPropertyDocumentation(this);
}

void Property::setContainer(PropertyContainer* father)
{
    this->father = father;
}

void Property::setPathValue(const ObjectIdentifier& path, const boost::any& value)
{
    path.setValue(value);
}

const boost::any Property::getPathValue(const ObjectIdentifier& path) const
{
    return path.getValue();
}

void Property::getPaths(std::vector<ObjectIdentifier>& paths) const
{
    paths.emplace_back(getContainer(), getName());
}

void Property::getPathsForCompletion(
    std::vector<ObjectIdentifier>& paths,
    const std::string&
) const
{
    getPaths(paths);
}

ObjectIdentifier Property::canonicalPath(const ObjectIdentifier& p) const
{
    return p;
}

namespace
{
// Property removal and destruction are observed on the thread whose callback
// removes the property. Sharing this state between document lanes lets one
// lane drain and delete a property that another lane still has on its call
// stack. Keep the queue and the active-callback depth with their owner thread.
thread_local std::vector<Property*> removedProperties;
thread_local int propertyCleanerDepth = 0;
}  // namespace

namespace App
{
/*!
 * \brief The PropertyCleaner struct
 * Make deleting dynamic property safer by postponing its destruction.
 *
 * Dynamic property can be removed at any time, even during triggering of
 * onChanged() signal of the removing property. This patch introduced
 * static function Property::destroy() to make it safer by queueing any
 * removed property, and only deleting them when no onChanged() call is
 * active. The queue belongs to the removing thread so that parallel document
 * lanes never destroy each other's properties.
 */
struct PropertyCleaner
{
    explicit PropertyCleaner(Property* p)
        : prop(p)
    {
        ++propertyCleanerDepth;
    }
    ~PropertyCleaner()
    {
        if (--propertyCleanerDepth) {
            return;
        }
        bool found = false;
        while (!removedProperties.empty()) {
            auto p = removedProperties.back();
            removedProperties.pop_back();
            if (p != prop) {
                p->setContainer(nullptr);
                delete p;
            }
            else {
                found = true;
            }
        }

        if (found) {
            removedProperties.push_back(prop);
        }
    }
    static void add(Property* prop);

    Property* prop;
};

void PropertyCleaner::add(Property* prop)
{
    removedProperties.push_back(prop);
}
}  // namespace App

void Property::destroy(Property* p)
{
    if (p) {
        // Is it necessary to nullify the container? May cause crash if any
        // onChanged() caller assumes a non-null container.
        //
        // p->setContainer(0);

        PropertyCleaner::add(p);
    }
}

bool Property::enableNotify(bool enable)
{
    bool isNotify = isNotifyEnabled();

    if (enable) {
        StatusBits.reset(DisableNotify);
    }
    else {
        StatusBits.set(DisableNotify);
    }
    return isNotify;
}

bool Property::isNotifyEnabled() const
{
    return !StatusBits.test(DisableNotify);
}

void Property::touch()
{
    Document::PropertyMutationFrameGuard frameGuard(
        father ? father->propertyMutationGuardDocument() : nullptr
    );
    std::optional<Document::WriterSpanScope> writerScope;
    if (father) {
        if (Document* doc = documentFromPropertyContainer(father)) {
            writerScope.emplace(*doc);
            enforceAtomicPresentationMutationTarget(doc);
        }
    }
    PropertyCleaner guard(this);
    StatusBits.set(Touched);
    publishPropertyMutation(*this, PropertyPublication::Touch);
    if (father && isNotifyEnabled()) {
        father->onEarlyChange(this);
        father->onChanged(this);
    }
}

void Property::purgeTouched()
{
    if (!isTouched()) {
        return;
    }
    std::optional<Document::WriterSpanScope> writerScope;
    if (father) {
        if (Document* doc = documentFromPropertyContainer(father)) {
            writerScope.emplace(*doc);
            enforceAtomicPresentationMutationTarget(doc);
        }
    }
    StatusBits.reset(Touched);
    publishPropertyMutation(*this, PropertyPublication::Value);
}

void Property::setReadOnly(bool readOnly)
{
    this->setStatus(App::Property::ReadOnly, readOnly);
}

void Property::hasSetValue()
{
    Document::PropertyMutationFrameGuard frameGuard(
        father ? father->propertyMutationGuardDocument() : nullptr
    );
    Base::ScopeGuard releaseWriterSpan([this]() noexcept {
        releaseLatestWriterSpan(this);
    });
    PropertyCleaner guard(this);
    publishPropertyMutation(*this, PropertyPublication::Value);
    if (father) {
        if (isNotifyEnabled()) {
            father->onChanged(this);
        }
        if (!testStatus(Busy)) {
            Base::BitsetLocker<decltype(StatusBits)> guard(StatusBits, Busy);
            if (Document* doc = documentFromPropertyContainer(father)) {
                doc->emitCollaborationPropertyChanged(*this);
            }
            else {
                signalChanged(*this);
            }
        }
    }
    StatusBits.set(Touched);
}

void Property::aboutToSetValue()
{
    Document::PropertyMutationFrameGuard frameGuard(
        father ? father->propertyMutationGuardDocument() : nullptr
    );
    if (father) {
        auto* document = documentFromPropertyContainer(father);
        std::shared_ptr<DocumentWriterGate> writerGate;
        if (document) {
            writerGate = document->d->writerGate;
            auto& state = writerSpanThreadState();
            state.pending.reserve(state.pending.size() + 1);
            {
                std::lock_guard lock(writerGate->mutex);
                const auto caller = std::this_thread::get_id();
                if (writerGate->exclusiveOwner != std::thread::id {} && writerGate->exclusiveOwner != caller) {
                    throw Base::RuntimeError(
                        "property mutation is unavailable while an admitted command is executing");
                }
                ++writerGate->activeWriterSpans;
            }
            state.pending.push_back({this, writerGate, state.nextSequence++});
        }
        try {
            if (document) {
                enforceAtomicPresentationMutationTarget(document);
            }
            father->onBeforeChange(this);
        }
        catch (...) {
            releaseLatestWriterSpan(this);
            throw;
        }
    }
}

void Property::verifyPath(const ObjectIdentifier& p) const
{
    p.verify(*this);
}

Property* Property::Copy() const
{
    // have to be reimplemented by a subclass!
    assert(0);
    return nullptr;
}

void Property::Paste(const Property& /*from*/)
{
    // have to be reimplemented by a subclass!
    assert(0);
}

void Property::setStatusValue(unsigned long status)
{
    // clang-format off
    static const unsigned long mask =
         (1<<PropDynamic)
        |(1<<PropNoRecompute)
        |(1<<PropReadOnly)
        |(1<<PropTransient)
        |(1<<PropOutput)
        |(1<<PropHidden)
        |(1<<PropNoPersist)
        |(1<<Busy);
    // clang-format on

    // User1..User3 are runtime re-entrancy lockers (Base::ObjectStatusLocker,
    // e.g. ViewProviderDocumentObject::updateView); they are never persisted
    // and are not observable state, so they are neither guarded nor published.
    // Otherwise another thread's or document's atomic presentation admission,
    // taken while a locker is alive, throws from the locker's destructor and
    // terminates. (User4 does not fit in StatusBits.)
    static constexpr unsigned long runtimeLockerMask =
        (1UL << User1) | (1UL << User2) | (1UL << User3);

    status &= ~mask;
    status |= StatusBits.to_ulong() & mask;
    unsigned long oldStatus = StatusBits.to_ulong();
    Document::PropertyMutationFrameGuard frameGuard(
        father ? father->propertyMutationGuardDocument() : nullptr
    );
    std::optional<Document::WriterSpanScope> writerScope;
    const bool onlyRuntimeLockerBits = ((status ^ oldStatus) & ~runtimeLockerMask) == 0;
    if (status != oldStatus && father && !onlyRuntimeLockerBits) {
        if (auto* document = documentFromPropertyContainer(father)) {
            writerScope.emplace(*document);
            enforceAtomicPresentationMutationTarget(document);
            // User3/Touched and other non-schema flags are temporary lockers
            // (e.g. GeoFeatureGroupExtension::extensionOnChanged). Persistence
            // schema still goes through DynamicProperty / setPropertyStatus;
            // ensurePropertyStatusMutationAllowed ignores those runtime bits.
            Internal::CollaborationStructuralMutationRecorder::
                ensurePropertyStatusMutationAllowed(*document, *this, oldStatus, status);
            capturePersistedStaticStatus(*this, *document, oldStatus, status);
        }
        else {
            // ViewProvider properties are GUI-owned containers. Their existing
            // pre-change path reaches GUI audit and the owning App transaction
            // before StatusBits is modified.
            father->onBeforeChange(this);
        }
    }
    StatusBits = decltype(StatusBits)(status);

    if (father) {
        if (status != oldStatus && !onlyRuntimeLockerBits) {
            publishPropertyMutation(*this, PropertyPublication::Status);
        }
        if (status != oldStatus) {
            father->onPropertyStatusChanged(*this, oldStatus);
        }
    }
}

void Property::setStatus(Status pos, bool on)
{
    auto bits = StatusBits;
    bits.set(pos, on);
    setStatusValue(bits.to_ulong());
}

bool Property::isSame(const Property& other) const
{
    if (&other == this) {
        return true;
    }
    if (other.getTypeId() != getTypeId() || getMemSize() != other.getMemSize()) {
        return false;
    }

    Base::StringWriter writer, writer2;
    Save(writer);
    other.Save(writer2);
    return writer.getString() == writer2.getString();
}

//**************************************************************************
//**************************************************************************
// PropertyListsBase
//++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++

void PropertyListsBase::_setPyObject(PyObject* value)
{
    std::vector<int> indices;
    std::vector<PyObject*> vals;
    Py::Object pySeq;

    if (PyDict_Check(value)) {
        Py::Dict dict(value);
        auto size = dict.size();
        vals.reserve(size);
        indices.reserve(size);
        int listSize = getSize();
        for (auto it = dict.begin(); it != dict.end(); ++it) {
            const auto& item = *it;
            PyObject* key = item.first.ptr();
            if (!PyLong_Check(key)) {
                throw Base::TypeError("expect key type to be integer");
            }
            long idx = PyLong_AsLong(key);
            if (idx == -1 && PyErr_Occurred()) {
                throw Py::Exception();
            }
            if (idx < -1 || idx > listSize) {
                throw Base::ValueError("index out of bound");
            }
            if (idx == -1 || idx == listSize) {
                idx = listSize;
                ++listSize;
            }
            indices.push_back(idx);
            vals.push_back(item.second.ptr());
        }
    }
    else {
        if (PySequence_Check(value)) {
            pySeq = value;
        }
        else {
            PyObject* iter = PyObject_GetIter(value);
            if (iter) {
                Py::Object pyIter(iter, true);
                pySeq = Py::asObject(PySequence_Fast(iter, ""));
            }
            else {
                PyErr_Clear();
                vals.push_back(value);
            }
        }
        if (!pySeq.isNone()) {
            Py::Sequence seq(pySeq);
            vals.reserve(seq.size());
            for (auto it = seq.begin(); it != seq.end(); ++it) {
                vals.push_back((*it).ptr());
            }
        }
    }
    setPyValues(vals, indices);
}


//**************************************************************************
//**************************************************************************
// PropertyLists
//++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++

TYPESYSTEM_SOURCE_ABSTRACT(App::PropertyLists, App::Property)

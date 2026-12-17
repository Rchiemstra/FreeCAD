// SPDX-License-Identifier: LGPL-2.1-or-later

/***************************************************************************
 *   Copyright (c) 2009 Werner Mayer <wmayer[at]users.sourceforge.net>     *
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

#include <map>
#include <memory>
#include <vector>
#include <string>

#include <boost/multi_index_container.hpp>
#include <boost/multi_index/hashed_index.hpp>
#include <boost/multi_index/sequenced_index.hpp>
#include <boost/multi_index/member.hpp>
#include <boost/multi_index/mem_fun.hpp>

#include <Base/Reader.h>
#include <Base/Tools.h>
#include <Base/UniqueNameManager.h>
#include <Base/Writer.h>

#include "DynamicProperty.h"
#include "Application.h"
#include "Document.h"
#include "private/CollaborationStructuralMutationRecorder.h"
#include "DocumentObject.h"
#include "DocumentWouldBlock.h"
#include "MutationClassification.h"
#include "Property.h"
#include "PropertyContainer.h"
#include "PropertyExpressionEngine.h"


FC_LOG_LEVEL_INIT("Property", true, true)


using namespace App;

namespace
{
struct StructuralSchemaPublicationSlot
{
    const PropertyContainer* container = nullptr;
    const char* name = nullptr;
};

// One named add on one container. Cleared on the first match so a nested
// observer add is not covered.
thread_local StructuralSchemaPublicationSlot structuralSchemaPublicationSlot;

bool takeSuppressedStructuralAdd(const PropertyContainer& container, const char* addedName)
{
    if (!addedName || !structuralSchemaPublicationSlot.container
        || !structuralSchemaPublicationSlot.name
        || structuralSchemaPublicationSlot.container != &container
        || std::strcmp(structuralSchemaPublicationSlot.name, addedName) != 0) {
        return false;
    }
    structuralSchemaPublicationSlot = {};
    return true;
}

void enforceStructuralPropertyMutation(PropertyContainer& container, const char*)
{
    if (Document* doc = documentFromPropertyContainer(&container)) {
        enforceAtomicPresentationMutationTarget(doc);
    }
}

// addedName is set only by addDynamicProperty. Other schema changes pass
// null and always publish.
void publishStructuralPropertyMutation(PropertyContainer& container, const char* addedName = nullptr)
{
    auto* document = documentFromPropertyContainer(&container);
    if (!document) {
        return;
    }

    MutationClassificationInput input {
        CollaborationMutationSource::DynamicPropertySchema,
        MutationKind::StructuralProperty,
        CollaborationPropertyFamily::NotApplicable,
        CollaborationContainerKind::Unknown,
        {},
        std::nullopt,
        {},
    };
    if (const auto* object = dynamic_cast<const DocumentObject*>(&container)) {
        // A removed object retained by undo still remembers its former
        // Document.  Its detached schema is not part of the live document and
        // must not publish a structural revision under a missing object name.
        if (!object->isAttachedToDocument() || object->getDocument() != document
            || !document->containsObject(object)) {
            return;
        }
        input.containerKind = CollaborationContainerKind::DocumentObject;
        input.objectName = object->getNameInDocument();
        input.stableObjectIdentity = document->collaborationObjectIdentity(*object);
    }
    else if (dynamic_cast<const Document*>(&container)) {
        input.containerKind = CollaborationContainerKind::Document;
    }
    const auto effects = classifyMutation(input);
    document->recordCollaborationAtomicPresentationEffects(effects);
    Internal::CollaborationStructuralMutationRecorder::record(*document, effects);
    // Audit and recorder above always run. Only one named add is unpublished.
    const bool keyedAdd = takeSuppressedStructuralAdd(container, addedName);
    if (keyedAdd || document->collaborationRevisionPublicationSuppressed(&container)) {
        return;
    }
    static_cast<void>(document->collaborationRevisions().publish(effects));
}
}  // namespace

namespace App
{
DynamicPropertySchemaPublicationSuppressor::DynamicPropertySchemaPublicationSuppressor(
    const PropertyContainer& container,
    const char* name) noexcept
    : _previousContainer(structuralSchemaPublicationSlot.container)
    , _previousName(structuralSchemaPublicationSlot.name)
{
    structuralSchemaPublicationSlot.container = &container;
    structuralSchemaPublicationSlot.name = name;
}

DynamicPropertySchemaPublicationSuppressor::~DynamicPropertySchemaPublicationSuppressor()
{
    structuralSchemaPublicationSlot.container = _previousContainer;
    structuralSchemaPublicationSlot.name = _previousName;
}
}  // namespace App

std::size_t CStringHasher::operator()(const char* s) const {
    if (!s) {
        return 0;
    }
    return boost::hash_range(s, s + std::strlen(s));
}

bool CStringHasher::operator()(const char* a, const char* b) const {
    if (!a) {
        return !b;
    }
    if (!b) {
        return false;
    }
    return std::strcmp(a, b) == 0;
}

namespace bmi = boost::multi_index;

struct DynamicProperty::Impl {
    bmi::multi_index_container<
    PropData,
    bmi::indexed_by<
        bmi::hashed_unique<bmi::const_mem_fun<PropData, const char*, &PropData::getName>,
                            CStringHasher,
                            CStringHasher>,
        bmi::hashed_unique<bmi::member<PropData, Property*, &PropData::property>>>>
    props;
    std::map<Property*, std::shared_ptr<PropertyExpressionContainer::DynamicLifetime>> expressionLives;
};


DynamicProperty::DynamicProperty(): impl(std::make_unique<Impl>()) {};

DynamicProperty::~DynamicProperty()
{
    clear();
}

void DynamicProperty::clear()
{
    auto& index = impl->props.get<0>();
    for (auto& v : index) {
        const auto owned = impl->expressionLives.find(v.property);
        if (owned == impl->expressionLives.end()) {
            delete v.property;
            continue;
        }
        static_cast<PropertyExpressionContainer*>(v.property)->withdrawExpressionContainer();
        if (owned->second.use_count() > 1) {
            v.property->myName = nullptr;
        }
        owned->second->clearedProperty = v.property;
        impl->expressionLives.erase(owned);
    }
    index.clear();
}

void DynamicProperty::getPropertyList(std::vector<Property*>& List) const
{
    for (auto& v : impl->props.get<0>()) {
        List.push_back(v.property);
    }
}

void DynamicProperty::getPropertyNamedList(
    std::vector<std::pair<const char*, Property*>>& List) const
{
    for (auto& v : impl->props.get<0>()) {
        List.emplace_back(v.getName(), v.property);
    }
}

void DynamicProperty::visitProperties(const std::function<void(Property*)>& visitor) const {
    for (auto& v : impl->props.get<0>()) {
        visitor(v.property);
    }
}

void DynamicProperty::getPropertyMap(std::map<std::string,Property*>& Map) const
{
    for (auto& v : impl->props.get<0>()) {
        Map[v.name] = v.property;
    }
}

Property* DynamicProperty::getDynamicPropertyByName(const char* name) const
{
    auto& index = impl->props.get<0>();
    auto it = index.find(name);
    if (it != index.end()) {
        return it->property;
    }
    return nullptr;
}

std::vector<std::string> DynamicProperty::getDynamicPropertyNames() const
{
    std::vector<std::string> names;
    auto& index = impl->props.get<0>();
    names.reserve(index.size());
    for (auto& v : index) {
        names.push_back(v.name);
    }
    return names;
}

short DynamicProperty::getPropertyType(const Property* prop) const
{
    return prop ? prop->getType() : 0;
}

short DynamicProperty::getPropertyType(const char* name) const
{
    auto& index = impl->props.get<0>();
    auto it = index.find(name);
    if (it != index.end()) {
        short attr = it->attr;
        if (it->hidden) {
            attr |= Prop_Hidden;
        }
        if (it->readonly) {
            attr |= Prop_ReadOnly;
        }
        return attr;
    }
    return 0;
}

const char* DynamicProperty::getPropertyGroup(const Property* prop) const
{
    auto& index = impl->props.get<1>();
    auto it = index.find(const_cast<Property*>(prop));
    if (it != index.end()) {
        return it->group.c_str();
    }
    return nullptr;
}

const char* DynamicProperty::getPropertyGroup(const char* name) const
{
    auto& index = impl->props.get<0>();
    auto it = index.find(name);
    if (it != index.end()) {
        return it->group.c_str();
    }
    return nullptr;
}

const char* DynamicProperty::getPropertyDocumentation(const Property* prop) const
{
    auto& index = impl->props.get<1>();
    auto it = index.find(const_cast<Property*>(prop));
    if (it != index.end()) {
        return it->doc.c_str();
    }
    return nullptr;
}


size_t DynamicProperty::size() const
{
    return impl->props.size();
}

const char* DynamicProperty::getPropertyDocumentation(const char* name) const
{
    auto& index = impl->props.get<0>();
    auto it = index.find(name);
    if (it != index.end()) {
        return it->doc.c_str();
    }
    return nullptr;
}

Property* DynamicProperty::addDynamicProperty(
    PropertyContainer& pc,
    std::string_view type,
    const char* cstrName,
    const char* group,
    const char* doc,
    short attr,
    bool ro,
    bool hidden
)
{
    enforceStructuralPropertyMutation(pc, cstrName);

    if (type.empty()) {
        type = "<null>";
    }

    std::string name {(cstrName && cstrName[0] != '\0') ? cstrName : ""};

    static ParameterGrp::handle hGrp =
        GetApplication().GetParameterGroupByPath("User parameter:BaseApp/Preferences/Document");
    if (hGrp->GetBool("AutoNameDynamicProperty", false)) {
        if (name.empty()) {
            name = type;
        }
        std::string uniqueName = getUniquePropertyName(pc, name.c_str());
        if (uniqueName != name) {
            FC_WARN(
                pc.getFullName() << " rename dynamic property from '" << name << "' to '"
                                 << uniqueName << "'"
            );
            name = uniqueName;
        }
    }
    else if (name.empty()) {
        name = "<null>";  // setting a bad name to trigger exception
    }

    auto prop = pc.getPropertyByName(name.c_str());
    if (prop && prop->getContainer() == &pc) {
        FC_THROWM(Base::NameError,
                  "Property " << pc.getFullName() << '.' << name << " already exists");
    }

    if (Base::Tools::getIdentifier(name) != name) {
        FC_THROWM(Base::NameError, "Invalid property name '" << name << "'");
    }

    Base::Type propType =
        Base::Type::getTypeIfDerivedFrom(type, App::Property::getClassTypeId(), true);
    if (propType.isBad()) {
        FC_THROWM(Base::TypeError,
                  "Invalid type " << type << " for property " << pc.getFullName() << '.' << name);
    }

    void* propInstance = propType.createInstance();
    if (!propInstance) {
        FC_THROWM(Base::RuntimeError,
                  "Failed to create property " << pc.getFullName() << '.' << name << " of type "
                                               << type);
    }

    std::unique_ptr<Property> property(static_cast<Property*>(propInstance));
    auto* pcProperty = property.get();
    auto* expressions = dynamic_cast<PropertyExpressionContainer*>(pcProperty);
    const auto lifetime = expressions && dynamic_cast<DocumentObject*>(&pc)
        ? std::make_shared<PropertyExpressionContainer::DynamicLifetime>() : nullptr;

    auto res = impl->props.get<0>()
                   .emplace(pcProperty, name.c_str(), nullptr, group, doc, attr, ro, hidden);
    if (lifetime) {
        try {
            impl->expressionLives.emplace(pcProperty, lifetime);
        }
        catch (...) {
            impl->props.get<0>().erase(res.first);
            throw;
        }
    }
    property.release();

    pcProperty->setContainer(&pc);
    pcProperty->myName = res.first->name.c_str();

    if (ro) {
        attr |= Prop_ReadOnly;
    }
    if (hidden) {
        attr |= Prop_Hidden;
    }

    pcProperty->syncType(attr);
    pcProperty->StatusBits.set((size_t)Property::PropDynamic);
    if (lifetime) {
        expressions->publishDynamicLifetime(lifetime);
    }

    publishStructuralPropertyMutation(pc, name.c_str());
    if (auto* document = documentFromPropertyContainer(&pc)) {
        document->emitCollaborationAppendDynamicProperty(*pcProperty);
    }
    else {
        GetApplication().signalAppendDynamicProperty(*pcProperty);
    }

    return pcProperty;
}

bool DynamicProperty::addProperty(Property* prop)
{
    if (!prop || !prop->hasName()) {
        return false;
    }
    auto& index = impl->props.get<0>();
#if BOOST_VERSION < 107500
    if (index.count(prop->getName())) {
        return false;
    }
#else
    if (index.contains(prop->getName())) {
        return false;
    }
#endif
    index.emplace(prop,
                  std::string(),
                  prop->getName(),
                  prop->getGroup(),
                  prop->getDocumentation(),
                  prop->getType(),
                  false,
                  false);
    if (auto* container = prop->getContainer()) {
        publishStructuralPropertyMutation(*container);
    }
    return true;
}

bool DynamicProperty::removeProperty(const Property* prop)
{
    auto& index = impl->props.get<1>();
    auto it = index.find(const_cast<Property*>(prop));
    if (it != index.end()) {
        auto* container = it->property->getContainer();
        index.erase(it);
        if (container) {
            publishStructuralPropertyMutation(*container);
        }
        return true;
    }
    return false;
}

bool DynamicProperty::removeDynamicProperty(const char* name)
{
    return removeDynamicPropertyImpl(name, nullptr);
}

bool DynamicProperty::removeDynamicPropertyForCellClear(
    const char* name, Internal::SpreadsheetCellRemovalPhysical& capability)
{
    return removeDynamicPropertyImpl(name, &capability);
}

bool DynamicProperty::removeDynamicPropertyImpl(
    const char* name, Internal::SpreadsheetCellRemovalPhysical* capability)
{
    auto& index = impl->props.get<0>();
    auto it = index.find(name);
    if (it != index.end()) {
        auto* gateContainer = it->property->getContainer();
        auto* gateDocument = documentFromPropertyContainer(gateContainer);
        std::unique_lock<std::recursive_mutex> commit;
        const auto position = impl->expressionLives.find(it->property);
        const auto lifetime = position != impl->expressionLives.end() ? position->second : nullptr;
        if (lifetime && gateDocument) {
            commit = std::unique_lock(gateDocument->collaborationCommitMutex(), std::try_to_lock);
            if (!commit.owns_lock()) {
                throw DocumentWouldBlock("Cannot remove an expression property while its document is editing");
            }
        }
        if (gateContainer) {
            enforceStructuralPropertyMutation(*gateContainer, name);
        }
        if (capability) {
            if (!gateContainer || !gateDocument) {
                throw Base::RuntimeError("spreadsheet cell removal Physical is detached");
            }
            Internal::CollaborationStructuralMutationRecorder::consumeCellClearPhysical(
                *capability, *gateDocument, *gateContainer, it->property, name);
        }
        else if (gateDocument) {
            Internal::CollaborationStructuralMutationRecorder::ensureDynamicPropertyRemovalAllowed(
                *gateDocument, *gateContainer, it->property);
        }
        if (it->property->testStatus(Property::LockDynamic)) {
            throw Base::RuntimeError("property is locked");
        }
        if (!it->property->testStatus(Property::PropDynamic)) {
            throw Base::RuntimeError("property is not dynamic");
        }
        Property* prop = it->property;
        PropertyContainer* container = prop->getContainer();
        Document* document = documentFromPropertyContainer(container);
        bool notificationDeferred = document
            && Internal::CollaborationStructuralMutationRecorder::
                dynamicPropertyNotificationDeferralRequired(*document);
        std::shared_ptr<std::string> retainedName;
        std::shared_ptr<bool> retainedPropertyArmed;
        std::shared_ptr<Property> retainedProperty;
        const char* indexedName = prop->myName;
        if (notificationDeferred) {
            retainedName = std::make_shared<std::string>(prop->getName());
            retainedPropertyArmed = std::make_shared<bool>(false);
            retainedProperty = std::shared_ptr<Property>(
                prop,
                [retainedPropertyArmed](Property* removed) {
                    if (*retainedPropertyArmed) {
                        removed->myName = nullptr;
                        // Deferred ownership outlives every removal observer,
                        // so PropertyCleaner recursion protection is no longer
                        // needed. Direct destruction is allocation-free and
                        // keeps post-commit barrier finalization noexcept.
                        removed->setContainer(nullptr);
                        delete removed;
                    }
                });
            prop->myName = retainedName->c_str();
            try {
                const bool deferred = Internal::CollaborationStructuralMutationRecorder::
                    emitRemoveDynamicProperty(
                        *document,
                        *container,
                        *prop,
                        retainedProperty,
                        retainedName);
                if (!deferred) {
                    notificationDeferred = false;
                    prop->myName = indexedName;
                    retainedProperty.reset();
                    retainedName.reset();
                }
                else {
                    prop->myName = retainedName->c_str();
                    *retainedPropertyArmed = true;
                }
            }
            catch (...) {
                prop->myName = indexedName;
                throw;
            }
        }
        else {
            GetApplication().signalRemoveDynamicProperty(*prop);
        }

        // Handle possible recursive calls of removeDynamicProperty
        bool removed = false;
        if (prop->myName) {
            if (lifetime) {
                static_cast<PropertyExpressionContainer*>(prop)->withdrawExpressionContainer();
                if (notificationDeferred) {
                    lifetime->deferredName = retainedName;
                    lifetime->deferredProperty = retainedProperty;
                }
                else {
                    lifetime->cleanerProperty = prop;
                }
                impl->expressionLives.erase(prop);
            }
            else if (!notificationDeferred) {
                Property::destroy(prop);
            }
            index.erase(it);
            if (!notificationDeferred) {
                // memory of myName has been freed
                prop->myName = nullptr;
            }
            removed = true;
        }
        if (removed && container) {
            if (capability) {
                Internal::CollaborationStructuralMutationRecorder::recordCellClearRemoval(*capability);
            }
            publishStructuralPropertyMutation(*container);
        }
        return true;
    }

    return false;
}

std::string DynamicProperty::getUniquePropertyName(const PropertyContainer& pc, const char* Name) const
{
    std::string cleanName = Base::Tools::getIdentifier(Name);

    // We test if the property already exists by finding it, which is not much more expensive than
    // having a separate propertyExists(name) method. This avoids building the UniqueNameManager
    // (which could also tell if the name exists) except in the relatively rare condition of
    // the name already existing.
    if (pc.getPropertyByName(cleanName.c_str()) == nullptr) {
        return cleanName;
    }
    Base::UniqueNameManager names;
    // Build the index of existing names.
    pc.visitProperties([&](Property* prop) {
        names.addExactName(prop->getName());
    });
    return names.makeUniqueName(cleanName);
}

void DynamicProperty::save(const Property* prop, Base::Writer& writer) const
{
    auto& index = impl->props.get<1>();
    auto it = index.find(const_cast<Property*>(prop));
    if (it != index.end()) {
        auto& data = *it;
        writer.Stream() << "\" group=\"" << Base::Persistence::encodeAttribute(data.group)
                        << "\" doc=\"" << Base::Persistence::encodeAttribute(data.doc)
                        << "\" attr=\"" << data.attr << "\" ro=\"" << data.readonly << "\" hide=\""
                        << data.hidden;
    }
}

Property* DynamicProperty::restore(PropertyContainer& pc,
                                   const char* PropName,
                                   const char* TypeName,
                                   const Base::XMLReader& reader)
{
    if (!reader.hasAttribute("group")) {
        return nullptr;
    }

    short attribute = 0;
    bool readonly = false, hidden = false;
    const char *group = nullptr, *doc = nullptr, *attr = nullptr, *ro = nullptr, *hide = nullptr;
    group = reader.getAttribute<const char*>("group");
    if (reader.hasAttribute("doc")) {
        doc = reader.getAttribute<const char*>("doc");
    }
    if (reader.hasAttribute("attr")) {
        attr = reader.getAttribute<const char*>("attr");
        if (attr) {
            std::istringstream str(attr);
            str >> attribute;
        }
    }
    if (reader.hasAttribute("ro")) {
        ro = reader.getAttribute<const char*>("ro");
        if (ro) {
            readonly = (ro[0] - 48) != 0;
        }
    }
    if (reader.hasAttribute("hide")) {
        hide = reader.getAttribute<const char*>("hide");
        if (hide) {
            hidden = (hide[0] - 48) != 0;
        }
    }

    return addDynamicProperty(pc, TypeName, PropName, group, doc, attribute, readonly, hidden);
}

DynamicProperty::PropData DynamicProperty::getDynamicPropertyData(const Property* prop) const
{
    auto& index = impl->props.get<1>();
    auto it = index.find(const_cast<Property*>(prop));
    if (it != index.end()) {
        return *it;
    }
    return {};
}

bool DynamicProperty::changeDynamicProperty(const Property* prop,
                                            const char* group,
                                            const char* doc)
{
    auto& index = impl->props.get<1>();
    auto it = index.find(const_cast<Property*>(prop));
    if (it == index.end()) {
        return false;
    }
    if (PropertyContainer* container = it->property->getContainer()) {
        enforceStructuralPropertyMutation(*container, prop ? prop->getName() : nullptr);
        if (Document* document = documentFromPropertyContainer(container)) {
            Internal::CollaborationStructuralMutationRecorder::
                ensurePropertySchemaMutationAllowed(*document, *container);
        }
    }
    if (group) {
        it->group = group;
    }
    if (doc) {
        it->doc = doc;
    }
    if (PropertyContainer* container = it->property->getContainer()) {
        publishStructuralPropertyMutation(*container);
    }
    return true;
}

bool DynamicProperty::renameDynamicProperty(Property* prop,
                                            const char* newName)
{
    auto& propIndex = impl->props.get<1>();
    auto propIt = propIndex.find(prop);
    if (propIt == propIndex.end()) {
        return false;
    }
    const PropData& data = *propIt;

    if (PropertyContainer* container = prop->getContainer()) {
        enforceStructuralPropertyMutation(*container, newName);
        if (Document* document = documentFromPropertyContainer(container)) {
            Internal::CollaborationStructuralMutationRecorder::
                ensurePropertySchemaMutationAllowed(*document, *container);
        }
    }

    if (propIt->property->testStatus(Property::LockDynamic)) {
        FC_THROWM(Base::RuntimeError, "Property " << prop->getName() << " is locked");
    }

    PropertyContainer* container = prop->getContainer();
    if (container->getPropertyByName(newName) != nullptr) {
        FC_THROWM(Base::NameError,
                  "Property " << container->getFullName() << '.' << newName << " already exists");
    }

    if (Base::Tools::getIdentifier(newName) != newName) {
        FC_THROWM(Base::NameError, "Invalid property name '" << newName << "'");
    }

    std::string oldName {data.getName()};
    auto& nameIndex = impl->props.get<0>();
    auto nameIt = nameIndex.find(data.getName());
    if (nameIt == nameIndex.end()) {
        // This should never happen
        FC_THROWM(Base::RuntimeError,
                  "Property " << data.getName() << " not found in index");
    }
    nameIndex.modify(nameIt, [&](PropData& d) {
        d.name = newName;
        d.pName = nullptr;
        // make sure that the property's name points to PropData.name that
        // manages the memory.
        d.property->myName = d.name.c_str();
    });

    publishStructuralPropertyMutation(*container);
    if (Document* document = documentFromPropertyContainer(container)) {
        Internal::CollaborationStructuralMutationRecorder::emitRenameDynamicProperty(
            *document, *container, *prop, std::move(oldName));
    }
    else {
        GetApplication().signalRenameDynamicProperty(*prop, oldName.c_str());
    }

    return true;
}

const char* DynamicProperty::getPropertyName(const Property* prop) const
{
    auto& index = impl->props.get<1>();
    auto it = index.find(const_cast<Property*>(prop));
    if (it != index.end()) {
        return it->getName();
    }
    return nullptr;
}
